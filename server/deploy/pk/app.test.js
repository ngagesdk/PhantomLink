'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const data = require('./data.json');
const { validateData, renderBoards, renderProfile, start } = require('./app.js');

class Node {
  constructor(tag) { this.tag = tag; this.children = []; this.textContent = ''; }
  append(...children) { this.children.push(...children); }
  replaceChildren(...children) { this.children = children; }
  remove() { this.removed = true; }
  setAttribute(name, value) { this[name] = value; }
}
global.document = { createElement: tag => new Node(tag) };
function text(node) { return [node.textContent, ...node.children.map(text)].join(' '); }
function nodes(node, tag) { return [...(node.tag === tag ? [node] : []), ...node.children.flatMap(child => nodes(child, tag))]; }

test('all boards render their rows, ranks and working profile links', () => {
  const players = validateData(data);
  const content = new Node('div');
  renderBoards(content, data, players);
  for (const title of ['All-Time Owners', 'Monthly Owners', 'All-Time Looters']) assert.match(text(content), new RegExp(title));
  assert.equal(nodes(content, 'table').length, 4);
  assert.equal(nodes(content, 'a').length, 12);
  assert.equal(nodes(content, 'a')[0].href, '?player=captain-example');
  assert.match(text(content), /Users Online/);
  assert.match(text(content), /Captain Example Area 17/);
  assert.match(text(content), /Unknown Example -/);
  assert.match(text(content), /Example Knight/);
  assert.match(text(content), /8,400/);
  assert.match(text(content), /1,250/);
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
    global.fetch = async () => ({ ok: true, json: async () => copy });
    let refresh;
    global.window = { setInterval: (callback, delay) => { refresh = callback; assert.equal(delay, 30000); } };
    await start();
    assert.match(text(content.children[0]), /Captain Example Area 17/);
    copy.onlineUsers[0].location = 'New location';
    refresh();
    await new Promise(resolve => setImmediate(resolve));
    assert.match(text(content.children[0]), /Captain Example New location/);
    assert.doesNotMatch(text(content.children[0]), /Area 17/);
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
  renderBoards(content, copy, players);
  assert.match(text(content), /Online user data is not available/);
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
  assert.equal(nodes(content, 'a').length, 4);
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
  assert.equal(nodes(content, 'a')[0].textContent, copy.players[0].name);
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
        assert.equal(url, 'data.json');
        return { ok, status: 404, json: async () => data };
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
