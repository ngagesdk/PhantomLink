'use strict';

const BOARDS = [
  ['allTimeOwners', 'All-Time Owners'],
  ['monthlyOwners', 'Monthly Owners'],
  ['allTimeLooters', 'All-Time Looters']
];
const ONLINE_REFRESH_MS = 5000;

function validateData(data) {
  function requireValue(condition, message) {
    if (!condition) throw new Error(message);
  }
  function text(value) { return typeof value === 'string' && value.trim().length > 0; }
  function nullableText(value) { return value === null || typeof value === 'string'; }
  function nullableNumber(value) { return value === null || (Number.isSafeInteger(value) && value >= 0); }
  function utcDate(value) {
    return typeof value === 'string' && /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{3})?Z$/.test(value) &&
      !Number.isNaN(Date.parse(value)) && new Date(value).toISOString().replace('.000Z', 'Z') === value.replace('.000Z', 'Z');
  }

  requireValue(data && typeof data === 'object' && data.version === 1, 'Unsupported or missing data version.');
  requireValue(text(data.description), 'Missing data description.');
  requireValue(utcDate(data.updatedAt), 'Invalid snapshot timestamp.');
  requireValue(data.auctionHistoryPartial === undefined || typeof data.auctionHistoryPartial === 'boolean', 'Invalid auction history status.');
  requireValue(Array.isArray(data.players), 'Players must be an array.');
  requireValue(data.onlineUsers === undefined || Array.isArray(data.onlineUsers), 'Online users must be an array.');
  const players = new Map();
  for (const player of data.players) {
    requireValue(player && typeof player.id === 'string' && player.id.length > 0 && typeof player.name === 'string' && player.name.length > 0 && !players.has(player.id), 'Invalid or duplicate player ID or name.');
    requireValue(nullableText(player.topUnit) && nullableText(player.throneRoom) && nullableText(player.vault) && nullableText(player.quote) && (player.location === undefined || nullableText(player.location)), `Invalid text fields for ${player.id}.`);
    requireValue(nullableNumber(player.loot) && nullableNumber(player.victoryPoints) && nullableNumber(player.labLevel), `Invalid statistics for ${player.id}.`);
    requireValue(['pvpUnitsOwned', 'pvpWins', 'pvpLosses'].every(key => player[key] === undefined || nullableNumber(player[key])), `Invalid optional statistics for ${player.id}.`);
    requireValue(player.topItems === null || (Array.isArray(player.topItems) && player.topItems.length <= 5 && player.topItems.every(text)), `Invalid top items for ${player.id}.`);
    requireValue(player.recentAuctions === null || (Array.isArray(player.recentAuctions) && player.recentAuctions.length <= 5 && player.recentAuctions.every(a => a && text(a.item) && utcDate(a.date) && text(a.result) && nullableNumber(a.loot))), `Invalid recent auctions for ${player.id}.`);
    players.set(player.id, player);
  }
  const onlineNames = new Set();
  for (const user of data.onlineUsers || []) {
    requireValue(user && text(user.name) && nullableText(user.location) &&
      (user.areaId === undefined || nullableNumber(user.areaId)) &&
      (user.mode === undefined || user.mode === null || user.mode === 'Ranked' || user.mode === 'Scrimmage'), 'Invalid online user.');
    const key = user.name.toLowerCase();
    requireValue(!onlineNames.has(key), `Duplicate online user: ${user.name}.`);
    onlineNames.add(key);
  }
  requireValue(data.leaderboards && typeof data.leaderboards === 'object', 'Missing leaderboards.');
  for (const [key] of BOARDS) {
    const board = data.leaderboards[key];
    requireValue(board && text(board.period) && (board.method === undefined || text(board.method)) && (board.entries === null || Array.isArray(board.entries)), `Invalid leaderboard: ${key}.`);
    const seen = new Set();
    for (const entry of board.entries || []) {
      requireValue(entry && players.has(entry.playerId) && !seen.has(entry.playerId) && Number.isSafeInteger(entry.rank) && entry.rank > 0 && (entry.value === undefined || (Number.isSafeInteger(entry.value) && entry.value >= 0)), `Invalid entry in ${key}.`);
      seen.add(entry.playerId);
    }
  }
  return players;
}

function element(tag, value) {
  const node = document.createElement(tag);
  if (value !== undefined) node.textContent = value.replace(/[^\x00-\x7F]/gu, char => /[\p{P}\p{S}]/u.test(char) ? '' : char);
  return node;
}

function display(value) {
  if (value === null || value === undefined || value === '') return '-';
  return typeof value === 'number' ? value.toLocaleString('en-US') : value;
}

function section(parent, title) {
  const node = element('section');
  node.append(element('h2', title));
  parent.append(node);
  return node;
}

function playerLink(player) {
  const link = element('a', player.name);
  link.href = `?player=${encodeURIComponent(player.id)}`;
  return link;
}

function validateMap(map) {
  if (!map || map.version !== 1 || map.width !== 528 || map.height !== 624 ||
      !Array.isArray(map.areas) || map.areas.length !== 42 || !Array.isArray(map.links) || map.links.length !== 44) {
    throw new Error('Invalid map manifest');
  }
  const ids = new Set();
  for (const area of map.areas) {
    if (!area || !Number.isInteger(area.id) || area.id < 0 || area.id >= 42 || ids.has(area.id) ||
        !Number.isInteger(area.page) || area.page < 0 || area.page >= 9 ||
        !Number.isInteger(area.x) || area.x < 0 || area.x >= map.width ||
        !Number.isInteger(area.y) || area.y < 0 || area.y >= map.height ||
        area.page !== Math.floor(area.x / 176) + 3 * Math.floor(area.y / 208) ||
        typeof area.name !== 'string' || !area.name.trim()) throw new Error('Invalid map area');
    ids.add(area.id);
  }
  for (const link of map.links) {
    if (!Array.isArray(link) || link.length !== 2 || !ids.has(link[0]) || !ids.has(link[1]) || link[0] === link[1]) {
      throw new Error('Invalid map road');
    }
  }
  return map;
}

function svgElement(tag, attributes) {
  const node = document.createElementNS('http://www.w3.org/2000/svg', tag);
  for (const [key, value] of Object.entries(attributes)) node.setAttribute(key, String(value));
  return node;
}

function onlineUsersTable(users, players, areas, selectArea) {
  const wrapper = element('div');
  wrapper.className = 'table-wrap';
  const table = element('table');
  const head = element('thead');
  const headingRow = element('tr');
  for (const label of ['User', 'Location', 'Mode']) {
    const th = element('th', label);
    th.scope = 'col';
    headingRow.append(th);
  }
  head.append(headingRow);
  table.append(head);
  const body = element('tbody');
  for (const user of users) {
    const row = element('tr');
    const name = element('td');
    const profile = [...players.values()].find(player => player.name.toLowerCase() === user.name.toLowerCase());
    const area = areas && areas.get(user.areaId);
    const nameNode = profile ? playerLink(profile) : element('span', user.name);
    if (profile) nameNode.setAttribute('data-online-focus', `player:${user.name}`);
    name.append(nameNode);
    const location = element('td', area && selectArea ? undefined : display(area ? area.name : user.location));
    if (area && selectArea) {
      const button = element('button', area.name);
      button.type = 'button';
      button.className = 'area-link';
      button.setAttribute('data-online-focus', `location:${user.name}`);
      button.addEventListener('click', () => selectArea(area.id, true));
      location.append(button);
    }
    row.append(name, location, element('td', display(user.mode)));
    body.append(row);
  }
  table.append(body);
  wrapper.append(table);
  return wrapper;
}

function renderWorldMap(panel, onlineUsers, players, state) {
  const container = element('div');
  container.className = 'world-map';
  container.append(element('h3', 'Live World Map'));
  panel.append(container);
  if (!state.map) {
    container.append(element('p', `Map unavailable: ${state.error || 'map data is not configured'}.`));
    return;
  }
  const layout = element('div');
  layout.className = 'world-map-layout';
  const svg = svgElement('svg', { viewBox: '-16 -16 560 656', role: 'group', 'aria-label': 'World map: select an area to see its players' });
  svg.classList.add('world-map-svg');
  const areas = new Map(state.map.areas.map(area => [area.id, area]));
  const users = onlineUsers || [];
  for (const [from, to] of state.map.links) {
    const a = areas.get(from), b = areas.get(to);
    svg.append(svgElement('line', { x1: a.x, y1: a.y, x2: b.x, y2: b.y, class: 'map-road' }));
  }
  const details = element('div');
  details.className = 'map-details';
  details.setAttribute('aria-live', 'polite');
  details.setAttribute('tabindex', '-1');
  const markers = new Map();
  function showAll() {
    state.selected = null;
    for (const marker of markers.values()) marker.setAttribute('aria-pressed', 'false');
    details.replaceChildren();
    if (onlineUsers === undefined) {
      details.append(element('p', 'Live player data is unavailable.'));
      return;
    }
    if (!users.length) {
      details.append(element('p', 'No users are currently online.'));
    } else {
      details.append(onlineUsersTable(users, players, areas, select));
    }
  }
  function select(id, focusDetails) {
    state.selected = id;
    for (const [markerId, marker] of markers) marker.setAttribute('aria-pressed', markerId === id ? 'true' : 'false');
    const area = areas.get(id);
    const present = users.filter(user => user.areaId === id);
    details.replaceChildren(element('h3', area.name));
    if (onlineUsers === undefined) {
      details.append(element('p', 'Live player data is unavailable.'));
    } else if (!present.length) {
      details.append(element('p', 'No mapped players reported in this area.'));
    } else {
      details.append(onlineUsersTable(present, players, areas, select));
    }
    const all = element('button', 'Show all areas');
    all.type = 'button';
    all.setAttribute('data-online-focus', 'show-all');
    all.addEventListener('click', showAll);
    details.append(all);
    if (focusDetails) all.focus();
  }
  for (const area of state.map.areas) {
    const count = users.filter(user => user.areaId === area.id).length;
    const label = `${area.name}: ${onlineUsers === undefined ? 'presence unavailable' : `${count} mapped online`}`;
    const marker = svgElement('g', { class: count ? 'map-marker map-marker-occupied' : 'map-marker', transform: `translate(${area.x} ${area.y})`, role: 'button', tabindex: '0', 'aria-label': label, 'aria-pressed': 'false', 'data-area-id': area.id, 'data-online-focus': `marker:${area.id}` });
    const title = svgElement('title', {});
    title.textContent = label;
    const text = svgElement('text', { x: 0, y: 4, 'text-anchor': 'middle' });
    text.textContent = onlineUsers === undefined ? '?' : String(count);
    marker.append(title);
    if (count) marker.append(svgElement('circle', { r: 16, class: 'map-marker-halo', 'aria-hidden': 'true' }));
    marker.append(svgElement('circle', { r: 12, class: 'map-marker-dot' }), text);
    marker.addEventListener('click', () => select(area.id));
    marker.addEventListener('keydown', event => {
      if (event.key === 'Enter' || event.key === ' ') { event.preventDefault(); select(area.id); }
    });
    markers.set(area.id, marker);
    svg.append(marker);
  }
  layout.append(svg, details);
  container.append(layout);
  if (areas.has(state.selected)) select(state.selected);
  else showAll();
}

function renderOnlineUsers(panel, onlineUsers, players, mapState) {
  panel.replaceChildren(element('h2', 'Users Online'));
  panel.refreshNotice = null;
  if (mapState) renderWorldMap(panel, onlineUsers, players, mapState);
  if (mapState && mapState.map) return;
  if (onlineUsers === undefined) {
    panel.append(element('p', 'Online user data is not available from this server version.'));
    return;
  }
  if (!onlineUsers.length) {
    panel.append(element('p', 'No users are currently online.'));
    return;
  }
  panel.append(onlineUsersTable(onlineUsers, players));
}

async function loadWorldMap(mapState) {
  try {
    const response = await fetch('map.json', { cache: 'no-store' });
    if (!response.ok) throw new Error(`map.json is unavailable (HTTP ${response.status})`);
    mapState.map = validateMap(await response.json());
    mapState.error = null;
    return true;
  } catch (error) {
    mapState.error = error.message;
    return false;
  }
}

function onlineViewKey(data) {
  return JSON.stringify([data.onlineUsers, data.players.map(player => [player.id, player.name])]);
}

async function refreshOnlineUsers(panel, mapState) {
  if (mapState.refreshing) return;
  mapState.refreshing = true;
  try {
    const response = await fetch('data.json', { cache: 'no-store' });
    if (!response.ok) throw new Error(`Could not load data.json (HTTP ${response.status}).`);
    const data = await response.json();
    const players = validateData(data);
    const mapChanged = !mapState.map && await loadWorldMap(mapState);
    const viewKey = onlineViewKey(data);
    if (mapChanged || viewKey !== mapState.viewKey || panel.refreshNotice) {
      const focused = document.activeElement;
      const focusKey = focused && panel.contains(focused) ? focused.getAttribute('data-online-focus') : null;
      renderOnlineUsers(panel, data.onlineUsers, players, mapState);
      mapState.viewKey = viewKey;
      if (focusKey !== null) {
        const target = Array.from(panel.querySelectorAll('[data-online-focus]')).find(node => node.getAttribute('data-online-focus') === focusKey);
        if (target) target.focus();
        else {
          const details = panel.querySelector('.map-details');
          if (details) details.focus();
        }
      }
    }
  } catch (error) {
    if (!panel.refreshNotice) {
      panel.refreshNotice = element('p');
      panel.refreshNotice.className = 'notice';
      panel.append(panel.refreshNotice);
    }
    panel.refreshNotice.textContent = `Unable to refresh online presence; the map and list may be stale: ${error.message}`;
  } finally {
    mapState.refreshing = false;
  }
}

function renderBoards(content, data, players, mapState) {
  const online = section(content, 'Users Online');
  online.id = 'online-users';
  renderOnlineUsers(online, data.onlineUsers, players, mapState);
  for (const [key, title] of BOARDS) {
    const board = data.leaderboards[key];
    const panel = section(content, title);
    panel.append(element('p', `Period: ${board.period}`));
    if (board.entries === null) {
      panel.append(element('p', 'Ranking unavailable: the server does not yet collect this leaderboard.'));
      continue;
    }
    if (!board.entries.length) {
      panel.append(element('p', 'No rankings available.'));
      continue;
    }
    const wrapper = element('div');
    wrapper.className = 'table-wrap';
    const table = element('table');
    const head = element('thead');
    const headingRow = element('tr');
    for (const label of ['Rank', 'Player', 'Top Unit', 'Loot', 'VP']) {
      const th = element('th', label);
      th.scope = 'col';
      headingRow.append(th);
    }
    head.append(headingRow);
    table.append(head);
    const body = element('tbody');
    for (const entry of [...board.entries].sort((a, b) => a.rank - b.rank)) {
      const player = players.get(entry.playerId);
      const row = element('tr');
      row.append(element('td', String(entry.rank)));
      const name = element('td');
      name.append(playerLink(player));
      row.append(name, element('td', display(player.topUnit)), element('td', display(player.loot)), element('td', display(player.victoryPoints)));
      body.append(row);
    }
    table.append(body);
    wrapper.append(table);
    panel.append(wrapper);
  }
  const directory = section(content, 'Players');
  if (!players.size) {
    directory.append(element('p', 'No players recorded.'));
  } else {
    const list = element('ul');
    for (const player of players.values()) {
      const item = element('li');
      item.append(playerLink(player));
      list.append(item);
    }
    directory.append(list);
  }
}

function definition(list, label, value) {
  list.append(element('dt', label), element('dd', value));
}

function renderProfile(content, data, player) {
  const panel = section(content, player.name);
  const back = element('a', 'Back to leaderboards');
  back.href = './';
  panel.append(back);
  const details = element('dl');
  for (const [key, title] of BOARDS) {
    const board = data.leaderboards[key];
    const entry = board.entries && board.entries.find(item => item.playerId === player.id);
    const unit = key === 'allTimeLooters' ? 'loot' : 'VP';
    const rank = board.entries === null ? '-' : entry ? `#${entry.rank}${entry.value === undefined ? '' : ` (${display(entry.value)} ${unit})`}` : 'Unranked';
    definition(details, `${title} (${board.period})`, rank);
  }
  for (const [label, key] of [['Top Unit', 'topUnit'], ['Victory Points (VP)', 'victoryPoints'], ['Lab Level', 'labLevel'], ['Loot', 'loot'], ['Location', 'location'], ['PvP Units Owned', 'pvpUnitsOwned'], ['PvP Wins', 'pvpWins'], ['PvP Losses', 'pvpLosses']]) {
    definition(details, label, display(player[key]));
  }
  panel.append(details);
  const items = section(content, 'Top Five Items');
  renderList(items, player.topItems, item => item);
  const auctions = section(content, 'Five Most Recent Auctions');
  if (data.auctionHistoryPartial) {
    auctions.append(element('p', 'Only results collected since tracking was enabled are available; older or uncollected auctions may be missing. Loot is the amount paid, received or refunded.'));
  }
  const sorted = player.recentAuctions === null ? null : [...player.recentAuctions].sort((a, b) => Date.parse(b.date) - Date.parse(a.date));
  renderList(auctions, sorted, auction => `${auction.item} - ${auction.result} - Loot: ${display(auction.loot)}`);
}

function renderList(panel, values, format) {
  if (values === null) {
    panel.append(element('p', '-'));
  } else if (!values.length) {
    panel.append(element('p', 'None recorded.'));
  } else {
    const list = element('ol');
    for (const value of values) list.append(element('li', format(value)));
    panel.append(list);
  }
}

async function start() {
  const status = document.getElementById('status');
  const content = document.getElementById('content');
  try {
    const response = await fetch('data.json', { cache: 'no-store' });
    if (!response.ok) throw new Error(`Could not load data.json (HTTP ${response.status}).`);
    const data = await response.json();
    const players = validateData(data);
    const id = new URLSearchParams(location.search).get('player');
    if (id !== null) {
      const player = players.get(id);
      if (!player) throw new Error('Player not found. Return to the leaderboards and select a player.');
      renderProfile(content, data, player);
    } else {
      const mapState = { map: null, error: null, selected: null, viewKey: onlineViewKey(data) };
      await loadWorldMap(mapState);
      renderBoards(content, data, players, mapState);
      if (typeof window !== 'undefined') {
        window.setInterval(() => {
          const online = document.getElementById('online-users');
          if (online) refreshOnlineUsers(online, mapState);
        }, ONLINE_REFRESH_MS);
      }
    }
    status.remove();
  } catch (error) {
    content.replaceChildren();
    status.textContent = `Unable to display the site: ${error.message}`;
    status.setAttribute('role', 'alert');
  }
}

if (typeof document !== 'undefined') start();
if (typeof module !== 'undefined') module.exports = { validateData, validateMap, renderBoards, renderProfile, start };
