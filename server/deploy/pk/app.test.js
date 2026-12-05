'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const data = require('./data.json');
const { validateData, validateMap, renderBoards, renderProfile, start } = require('./app.js');

class Node {
  constructor(tag) { this.tag = tag; this.children = []; this.textContent = ''; this.events = {}; this.classList = { add: name => { this.className = name; } }; }
  append(...children) { this.children.push(...children); }
  replaceChildren(...children) { this.children = children; }
  remove() { this.removed = true; }
  setAttribute(name, value) { this[name] = value; }
  addEventListener(name, callback) { this.events[name] = callback; }
  focus() { this.focused = true; }
}
global.document = { createElement: tag => new Node(tag), createElementNS: (ns, tag) => new Node(tag) };
function fixtureMap() {
  return { version: 1, width: 528, height: 624,
    areas: Array.from({ length: 42 }, (_, id) => ({ id, page: Math.floor(id * 10 / 176) + 3 * Math.floor(id * 10 / 208), x: id * 10, y: id * 10, name: `Area ${id}` })),
    links: Array.from({ length: 44 }, (_, i) => [i % 42, (i + 1) % 42]) };
}
function text(node) { return [node.textContent, ...node.children.map(text)].join(' '); }
function nodes(node, tag) { return [...(node.tag === tag ? [node] : []), ...node.children.flatMap(child => nodes(child, tag))]; }

test('all boards render their rows, ranks and working profile links', () => {
  const players = validateData(data);
  const content = new Node('div');
  renderBoards(content, data, players);
  for (const title of ['All-Time Owners', 'Monthly Owners', 'All-Time Looters']) assert.match(text(content), new RegExp(title));
  assert.equal(nodes(content, 'table').length, 4);
  assert.equal(nodes(content, 'a').length, 14);
  assert.equal(nodes(content, 'a')[0].href, '?player=captain-example');
  assert.match(text(content), /Users Online/);
  assert.match(text(content), /Captain Example Area 17/);
  assert.match(text(content), /Unknown Example -/);
  assert.match(text(content), /Example Knight/);
  assert.match(text(content), /8,400/);
  assert.match(text(content), /1,250/);
});

test('map shows players once, including unknown areas, and filters by selected area', () => {
  const copy = structuredClone(data);
  const content = new Node('div');
  const state = { map: validateMap(fixtureMap()), selected: null };
  renderBoards(content, copy, validateData(copy), state);
  const online = content.children[0];
  assert.doesNotMatch(text(online), /Schematic area locations|Player locations are last reported|Snapshot:/);
  assert.equal(nodes(online, 'line').length, 44);
  const markers = nodes(online, 'g');
  assert.equal(markers.length, 42);
  assert.equal(markers[17]['aria-label'], 'Area 17: 2 mapped online');
  assert.equal(markers[17].class, 'map-marker map-marker-occupied');
  assert.equal(nodes(markers[17], 'circle').length, 2);
  assert.equal(markers[0].class, 'map-marker map-marker-occupied');
  assert.equal(markers[25].class, 'map-marker map-marker-occupied');
  assert.equal(markers[18].class, 'map-marker');
  assert.equal(nodes(markers[18], 'circle').length, 1);
  const details = nodes(online, 'div').find(node => node.className === 'map-details');
  assert.match(text(details), /Captain Example\s+Area 17/);
  assert.match(text(details), /Navigator Example\s+Area 17/);
  assert.match(text(details), /Sailor Example\s+Area 25/);
  assert.match(text(details), /Traveler Example\s+Area 0/);
  assert.match(text(details), /Unknown Example\s+-/);
  assert.equal(nodes(online, 'table').length, 1);
  assert.equal(nodes(details, 'table').length, 1);
  assert.deepEqual(nodes(details, 'th').map(th => th.textContent), ['User', 'Location', 'Mode']);
  assert.equal(nodes(details, 'tbody')[0].children.length, 5);
  assert.ok(nodes(details, 'tbody')[0].children.every(row => row.children.length === 3));
  assert.equal((text(online).match(/Captain Example/g) || []).length, 1);
  assert.equal((text(online).match(/Unknown Example/g) || []).length, 1);
  const rows = nodes(details, 'tbody')[0].children;
  assert.equal(nodes(rows[1].children[1], 'button').length, 0);
  const areaButton = nodes(rows[0].children[1], 'button')[0];
  assert.equal(areaButton.type, 'button');
  assert.equal(areaButton.textContent, 'Area 17');
  areaButton.events.click();
  assert.equal(state.selected, 17);
  assert.equal(markers[17]['aria-pressed'], 'true');
  assert.equal(nodes(details, 'button').find(button => button.textContent === 'Show all areas').focused, true);
  assert.match(text(details), /Captain Example\s+Area 17.*Navigator Example\s+Area 17/);
  assert.equal(nodes(details, 'tbody')[0].children.length, 2);
  assert.doesNotMatch(text(details), /Sailor Example|Unknown Example/);
  let prevented = false;
  markers[18].events.keydown({ key: ' ', preventDefault: () => { prevented = true; } });
  assert.equal(prevented, true);
  assert.match(text(online), /No mapped players reported/);
  nodes(details, 'button').find(button => button.textContent === 'Show all areas').events.click();
  assert.equal(state.selected, null);
  assert.equal(markers[18]['aria-pressed'], 'false');
  assert.match(text(details), /Captain Example\s+Area 17/);
  assert.match(text(details), /Unknown Example\s+-/);
  assert.equal(nodes(details, 'tbody')[0].children.length, 5);
});

test('map rejects invalid metadata and older snapshots remain unmapped', () => {
  for (const mutate of [
    m => { m.areas[1].id = 0; }, m => { m.areas[0].x = 528; },
    m => { m.links[0][1] = 42; }, m => { m.areas.pop(); }
  ]) {
    const map = fixtureMap();
    mutate(map);
    assert.throws(() => validateMap(map));
  }
  const copy = structuredClone(data);
  copy.onlineUsers[0].areaId = -1;
  assert.throws(() => validateData(copy));
  delete copy.onlineUsers[0].areaId;
  const content = new Node('div');
  renderBoards(content, copy, validateData(copy), { map: fixtureMap(), selected: null });
  const online = content.children[0];
  assert.equal(nodes(online, 'g')[17]['aria-label'], 'Area 17: 1 mapped online');
  const details = nodes(online, 'div').find(node => node.className === 'map-details');
  assert.match(text(details), /Navigator Example\s+Area 17/);
  assert.match(text(details), /Captain Example\s+Area 17/);
  assert.match(text(details), /Unknown Example\s+-/);
  assert.equal(nodes(online, 'table').length, 1);
  assert.equal(nodes(details, 'table').length, 1);
  assert.equal(nodes(nodes(details, 'tbody')[0].children[0].children[1], 'button').length, 0);
});

test('online mode is shown in mapped, filtered and fallback tables', () => {
  const copy = structuredClone(data);
  copy.onlineUsers[0].mode = 'Ranked';
  copy.onlineUsers[1].mode = null;
  copy.onlineUsers[2].mode = 'Scrimmage';
  const players = validateData(copy);
  const content = new Node('div');
  renderBoards(content, copy, players, { map: fixtureMap(), selected: null });
  const online = content.children[0];
  const details = nodes(online, 'div').find(node => node.className === 'map-details');
  assert.match(text(details), /Captain Example\s+Area 17\s+Ranked/);
  assert.match(text(details), /Navigator Example\s+Area 17\s+Scrimmage/);
  assert.match(text(details), /Unknown Example\s+-\s+-/);
  nodes(online, 'g')[17].events.click();
  assert.match(text(details), /Captain Example\s+Area 17\s+Ranked/);
  assert.match(text(details), /Navigator Example\s+Area 17\s+Scrimmage/);
  const fallback = new Node('div');
  renderBoards(fallback, copy, players);
  assert.match(text(fallback.children[0]), /Captain Example Area 17 Ranked/);
  assert.match(text(fallback.children[0]), /Navigator Example Area 17 Scrimmage/);
  copy.onlineUsers[0].mode = 'invalid';
  assert.throws(() => validateData(copy), /Invalid online user/);
});

test('online locations use live area names independently of profiles', () => {
  const copy = structuredClone(data);
  copy.players[0].location = 'Saved location';
  copy.onlineUsers[0].location = 'Live location';
  const content = new Node('div');
  renderBoards(content, copy, validateData(copy));
  assert.match(text(content.children[0]), /Captain Example Live location/);
  assert.doesNotMatch(text(content.children[0]), /Saved location/);
});

test('online refresh displays the latest live location', async () => {
  const originalFetch = global.fetch;
  const originalDocument = global.document;
  const originalLocation = global.location;
  const originalWindow = global.window;
  try {
    const copy = structuredClone(data);
    const status = new Node('p');
    const content = new Node('div');
    global.document = {
      createElement: tag => new Node(tag),
      getElementById: id => id === 'status' ? status : id === 'content' ? content : content.children[0]
    };
    global.location = { search: '' };
    global.fetch = async url => url === 'map.json' ? { ok: false, status: 404 } : { ok: true, json: async () => copy };
    let refresh;
    global.window = { setInterval: (callback, delay) => { refresh = callback; assert.equal(delay, 5000); } };
    await start();
    assert.match(text(content.children[0]), /Captain Example Area 17/);
    copy.onlineUsers[0].location = 'New location';
    refresh();
    await new Promise(resolve => setImmediate(resolve));
    assert.match(text(content.children[0]), /Captain Example New location/);
    assert.doesNotMatch(text(content.children[0]), /Captain Example Area 17/);
    copy.onlineUsers[0].mode = 'Ranked';
    refresh();
    await new Promise(resolve => setImmediate(resolve));
    assert.match(text(content.children[0]), /Captain Example New location Ranked/);
    copy.onlineUsers[0].mode = 'Scrimmage';
    refresh();
    await new Promise(resolve => setImmediate(resolve));
    assert.match(text(content.children[0]), /Captain Example New location Scrimmage/);
  } finally {
    global.fetch = originalFetch;
    global.document = originalDocument;
    global.location = originalLocation;
    global.window = originalWindow;
  }
});

test('a map that becomes available is loaded automatically without a page reload', async () => {
  const originalFetch = global.fetch;
  const originalDocument = global.document;
  const originalLocation = global.location;
  const originalWindow = global.window;
  try {
    const status = new Node('p');
    const content = new Node('div');
    global.document = {
      createElement: tag => new Node(tag), createElementNS: (ns, tag) => new Node(tag),
      getElementById: id => id === 'status' ? status : id === 'content' ? content : content.children[0]
    };
    global.location = { search: '' };
    let available = false, refresh;
    global.fetch = async (url, options) => {
      assert.equal(options.cache, 'no-store');
      return url === 'map.json' ? (available ? { ok: true, json: async () => fixtureMap() } : { ok: false, status: 404 }) :
        { ok: true, json: async () => structuredClone(data) };
    };
    global.window = { setInterval: callback => { refresh = callback; } };
    await start();
    assert.match(text(content.children[0]), /Map unavailable/);
    available = true;
    refresh();
    await new Promise(resolve => setImmediate(resolve));
    assert.doesNotMatch(text(content.children[0]), /Map unavailable/);
    assert.equal(nodes(content, 'g')[17]['aria-label'], 'Area 17: 2 mapped online');
  } finally {
    global.fetch = originalFetch;
    global.document = originalDocument;
    global.location = originalLocation;
    global.window = originalWindow;
  }
});

test('older snapshots keep rendering and mark online data unavailable', () => {
  const copy = structuredClone(data);
  delete copy.onlineUsers;
  const players = validateData(copy);
  const content = new Node('div');
  renderBoards(content, copy, players, { map: fixtureMap(), selected: 17 });
  assert.match(text(content), /Live player data is unavailable/);
  assert.equal(nodes(content.children[0], 'table').length, 0);
  assert.match(nodes(content, 'g')[17]['aria-label'], /presence unavailable/);
  assert.equal(nodes(content, 'g')[17].class, 'map-marker');
});

test('map and selected area update together and failures retain the previous snapshot', async () => {
  const originalFetch = global.fetch;
  const originalDocument = global.document;
  const originalLocation = global.location;
  const originalWindow = global.window;
  try {
    const copy = structuredClone(data);
    copy.onlineUsers = copy.onlineUsers.filter(user => user.name !== 'Navigator Example');
    const status = new Node('p');
    const content = new Node('div');
    global.document = {
      createElement: tag => new Node(tag), createElementNS: (ns, tag) => new Node(tag),
      getElementById: id => id === 'status' ? status : id === 'content' ? content : content.children[0]
    };
    global.location = { search: '' };
    let fail = false, refresh;
    global.fetch = async url => url === 'map.json' ? { ok: true, json: async () => fixtureMap() } :
      fail ? { ok: false, status: 503 } : { ok: true, json: async () => copy };
    global.window = { setInterval: callback => { refresh = callback; } };
    await start();
    nodes(content, 'g')[17].events.click();
    const marker = nodes(content, 'g')[17];
    refresh();
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(nodes(content, 'g')[17], marker);
    copy.onlineUsers[0].areaId = 18;
    copy.onlineUsers[0].location = 'Area 18';
    refresh();
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(nodes(content, 'g')[17]['aria-label'], 'Area 17: 0 mapped online');
    assert.equal(nodes(content, 'g')[18]['aria-label'], 'Area 18: 1 mapped online');
    assert.equal(nodes(content, 'g')[17].class, 'map-marker');
    assert.equal(nodes(content, 'g')[18].class, 'map-marker map-marker-occupied');
    assert.equal(nodes(content, 'g')[17]['aria-pressed'], 'true');
    assert.match(text(content.children[0]), /No mapped players reported/);
    fail = true;
    refresh();
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(nodes(content, 'g')[18]['aria-label'], 'Area 18: 1 mapped online');
    assert.match(text(content.children[0]), /map and list may be stale.*HTTP 503/);
    fail = false;
    refresh();
    await new Promise(resolve => setImmediate(resolve));
    assert.doesNotMatch(text(content.children[0]), /map and list may be stale/);
    assert.equal(nodes(content, 'g')[18]['aria-label'], 'Area 18: 1 mapped online');
  } finally {
    global.fetch = originalFetch;
    global.document = originalDocument;
    global.location = originalLocation;
    global.window = originalWindow;
  }
});

test('ranking methods are not displayed', () => {
  const copy = structuredClone(data);
  copy.leaderboards.monthlyOwners.method = 'Approximation: peak VP reported this UTC month';
  copy.players[0].pvpUnitsOwned = null;
  const players = validateData(copy);
  const boards = new Node('div');
  renderBoards(boards, copy, players);
  assert.doesNotMatch(text(boards), /Approximation|Ranking score|Peak VP/);
  const profile = new Node('div');
  renderProfile(profile, copy, players.get('captain-example'));
  assert.match(text(profile), /#2/);
  copy.leaderboards.monthlyOwners.entries[1].value = 1250;
  const shown = new Node('div');
  renderProfile(shown, copy, players.get('captain-example'));
  assert.match(text(shown), /#2 \(1,250 VP\)/);
  assert.doesNotMatch(text(profile), /score|inputs/);
  assert.match(text(profile), /PvP Units Owned/);
  assert.doesNotMatch(text(profile), /Approximation: peak VP reported this UTC month/);
  copy.leaderboards.monthlyOwners.entries[1].rank = 0;
  assert.throws(() => validateData(copy));
});

test('profile displays all statistics, rankings, five items and five auctions', () => {
  const content = new Node('div');
  renderProfile(content, data, validateData(data).get('captain-example'));
  const output = text(content);
  for (const part of ['#1', '#2', '8,400', '1,250', 'Lab Level', 'Example Knight']) assert.ok(output.includes(part), part);
  for (const part of ['My Throne Room', 'My Vault', 'My Quote', 'Skill Rating']) assert.ok(!output.includes(part), part);
  assert.equal(nodes(content, 'li').length, 10);
  assert.ok(output.indexOf('Example Helm') < output.indexOf('Example Axe'));
  assert.match(output, /Example Helm - Sold - Loot: 450/);
  for (const auction of data.players[0].recentAuctions) assert.ok(!output.includes(auction.date));
  assert.doesNotMatch(output, /[^\x00-\x7F]/);
});

test('auctions remain sorted newest first without displaying dates', () => {
  const copy = structuredClone(data);
  copy.players[0].recentAuctions.reverse();
  const content = new Node('div');
  renderProfile(content, copy, validateData(copy).get('captain-example'));
  const output = text(content);
  assert.ok(output.indexOf('Example Helm') < output.indexOf('Example Axe'));
  for (const auction of copy.players[0].recentAuctions) assert.ok(!output.includes(auction.date));
});

test('unknown and empty values remain distinct and omitted board entries are unranked', () => {
  const players = validateData(data);
  const unavailable = new Node('div');
  renderProfile(unavailable, data, players.get('sailor-example'));
  assert.match(text(unavailable), /Unranked/);
  assert.match(text(unavailable), /(^| )- /);
  const empty = new Node('div');
  renderProfile(empty, data, players.get('navigator-example'));
  assert.match(text(empty), /None recorded/);
});

test('unavailable boards do not imply unranked players and directory remains usable', () => {
  const copy = structuredClone(data);
  for (const board of Object.values(copy.leaderboards)) board.entries = null;
  const players = validateData(copy);
  const content = new Node('div');
  renderBoards(content, copy, players);
  assert.match(text(content), /Ranking unavailable/);
  assert.equal(nodes(content, 'a').length, 6);
  const profile = new Node('div');
  renderProfile(profile, copy, players.get('captain-example'));
  assert.doesNotMatch(text(profile), /Unranked/);
  assert.match(text(profile), /(^| )- /);
});

test('partial auction history is labeled and rendered', () => {
  const copy = structuredClone(data);
  copy.auctionHistoryPartial = true;
  const content = new Node('div');
  renderProfile(content, copy, validateData(copy).get('captain-example'));
  assert.match(text(content), /Five Most Recent Auctions/);
  assert.match(text(content), /older or uncollected auctions may be missing/);
  assert.match(text(content), /Example Helm/);
});

test('bad or inconsistent data is rejected', () => {
  for (const mutate of [
    d => { d.version = 2; },
    d => { d.players[0].loot = -1; },
    d => { delete d.players[0].quote; },
    d => { d.players[0].topItems.push('Sixth'); },
    d => { d.players[0].recentAuctions[0].date = '2026-02-30T12:00:00Z'; },
    d => { d.onlineUsers[0].location = 17; },
    d => { d.onlineUsers.push({ name: 'CAPTAIN EXAMPLE', location: null }); },
    d => { d.leaderboards.monthlyOwners.entries[0].playerId = 'missing'; },
    d => { d.leaderboards.allTimeOwners.entries.push(d.leaderboards.allTimeOwners.entries[0]); }
  ]) {
    const copy = structuredClone(data);
    mutate(copy);
    assert.throws(() => validateData(copy));
  }
});

test('non-ASCII punctuation and symbols are removed from displayed player text', () => {
  const copy = structuredClone(data);
  copy.players[0].topUnit = 'Caf\u00e9\u2014brave\u2026 \ud83d\ude80';
  const content = new Node('div');
  renderProfile(content, copy, validateData(copy).get('captain-example'));
  assert.match(text(content), /Caf\u00e9brave/);
  assert.doesNotMatch(text(content), /[\u2014\u2026\ud83d\ude80]/u);
  assert.equal(copy.players[0].topUnit, 'Caf\u00e9\u2014brave\u2026 \ud83d\ude80');
});

test('ties, zero statistics, and unsafe text are handled without HTML interpretation', () => {
  const copy = structuredClone(data);
  copy.players[0].name = '<img src=x onerror=alert(1)>';
  copy.players[0].loot = 0;
  copy.leaderboards.allTimeOwners.entries[1].rank = 1;
  const content = new Node('div');
  renderBoards(content, copy, validateData(copy));
  assert.equal(nodes(content, 'img').length, 0);
  assert.ok(nodes(content, 'a').some(link => link.textContent === copy.players[0].name));
  assert.match(text(content), /\b0\b/);
});

test('startup loads data, routes profiles, and reports missing profiles and failed requests', async () => {
  const originalFetch = global.fetch;
  const originalDocument = global.document;
  const originalLocation = global.location;
  try {
    for (const [search, ok, expected] of [
      ['', true, 'Monthly Owners'],
      ['?player=captain-example', true, 'Five Most Recent Auctions'],
      ['?player=missing', true, 'Player not found'],
      ['', false, 'HTTP 404']
    ]) {
      const status = new Node('p');
      const content = new Node('div');
      global.document = { createElement: tag => new Node(tag), getElementById: id => id === 'status' ? status : content };
      global.location = { search };
      global.fetch = async url => {
        assert.ok(url === 'data.json' || url === 'map.json');
        return url === 'map.json' ? { ok: false, status: 404 } : { ok, status: 404, json: async () => data };
      };
      await start();
      assert.ok((text(content) + status.textContent).includes(expected), expected);
      if (search === '?player=missing' || !ok) {
        assert.equal(status.role, 'alert');
        assert.equal(content.children.length, 0);
      } else {
        assert.equal(status.removed, true);
        assert.doesNotMatch(text(content), /Snapshot generated/);
        assert.ok(!text(content).includes(data.updatedAt));
      }
    }
  } finally {
    global.fetch = originalFetch;
    global.document = originalDocument;
    global.location = originalLocation;
  }
});
