'use strict';

const BOARDS = [
  ['allTimeOwners', 'All-Time Owners'],
  ['monthlyOwners', 'Monthly Owners'],
  ['allTimeLooters', 'All-Time Looters']
];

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
  const players = new Map();
  for (const player of data.players) {
    requireValue(player && typeof player.id === 'string' && player.id.length > 0 && typeof player.name === 'string' && player.name.length > 0 && !players.has(player.id), 'Invalid or duplicate player ID or name.');
    requireValue(nullableText(player.topUnit) && nullableText(player.throneRoom) && nullableText(player.vault) && nullableText(player.quote), `Invalid text fields for ${player.id}.`);
    requireValue(nullableNumber(player.loot) && nullableNumber(player.victoryPoints) && nullableNumber(player.skillRating) && nullableNumber(player.labLevel), `Invalid statistics for ${player.id}.`);
    requireValue(['pvpUnitsOwned', 'pvpWins', 'pvpLosses', 'unitCount', 'unitLevel'].every(key => player[key] === undefined || nullableNumber(player[key])), `Invalid optional statistics for ${player.id}.`);
    requireValue(player.statsSource === undefined || player.statsSource === null || ['synced-save', 'game-summary'].includes(player.statsSource), `Invalid statistics source for ${player.id}.`);
    requireValue(player.saveUploadedAt === undefined || player.saveUploadedAt === null || utcDate(player.saveUploadedAt), `Invalid save timestamp for ${player.id}.`);
    requireValue(player.topItems === null || (Array.isArray(player.topItems) && player.topItems.length <= 5 && player.topItems.every(text)), `Invalid top items for ${player.id}.`);
    requireValue(player.recentAuctions === null || (Array.isArray(player.recentAuctions) && player.recentAuctions.length <= 5 && player.recentAuctions.every(a => a && text(a.item) && utcDate(a.date) && text(a.result) && nullableNumber(a.loot))), `Invalid recent auctions for ${player.id}.`);
    players.set(player.id, player);
  }
  requireValue(data.leaderboards && typeof data.leaderboards === 'object', 'Missing leaderboards.');
  for (const [key] of BOARDS) {
    const board = data.leaderboards[key];
    requireValue(board && text(board.period) && (board.method === undefined || text(board.method)) && (board.entries === null || Array.isArray(board.entries)), `Invalid leaderboard: ${key}.`);
    const seen = new Set();
    for (const entry of board.entries || []) {
      requireValue(entry && players.has(entry.playerId) && !seen.has(entry.playerId) && Number.isSafeInteger(entry.rank) && entry.rank > 0 && (entry.score === undefined || (Number.isSafeInteger(entry.score) && entry.score >= 0)) && ['peakVictoryPoints', 'peakLoot'].every(field => entry[field] === undefined || (Number.isSafeInteger(entry[field]) && entry[field] >= 0)), `Invalid entry in ${key}.`);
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
  if (value === null || value === undefined || value === '') return 'Unavailable';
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

function renderBoards(content, data, players) {
  for (const [key, title] of BOARDS) {
    const board = data.leaderboards[key];
    const panel = section(content, title);
    panel.append(element('p', `Period: ${board.period}`));
    if (board.method) panel.append(element('p', board.method));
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
    const hasScores = board.entries.some(entry => entry.score !== undefined);
    const hasPeaks = board.entries.some(entry => entry.peakVictoryPoints !== undefined || entry.peakLoot !== undefined);
    for (const label of ['Rank', 'Player', 'Top Unit', 'Loot', 'VP', ...(hasScores ? ['Ranking score'] : []), ...(hasPeaks ? ['Peak VP', 'Peak loot'] : [])]) {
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
      if (hasScores) row.append(element('td', entry.score === undefined ? 'Unavailable' : display(entry.score)));
      if (hasPeaks) row.append(element('td', entry.peakVictoryPoints === undefined ? 'Unavailable' : display(entry.peakVictoryPoints)), element('td', entry.peakLoot === undefined ? 'Unavailable' : display(entry.peakLoot)));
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
  back.href = 'index.html';
  panel.append(back);
  const details = element('dl');
  for (const [key, title] of BOARDS) {
    const board = data.leaderboards[key];
    const entry = board.entries && board.entries.find(item => item.playerId === player.id);
    const rank = board.entries === null ? 'Unavailable' : entry ? `#${entry.rank}${entry.score === undefined ? '' : ` (score: ${display(entry.score)})`}` : 'Unranked';
    definition(details, `${title} (${board.period})`, rank);
    if (entry && entry.peakVictoryPoints !== undefined && entry.peakLoot !== undefined) definition(details, `${title} inputs`, `Peak VP: ${display(entry.peakVictoryPoints)}; peak loot: ${display(entry.peakLoot)}`);
    if (board.method) definition(details, `${title} method`, board.method);
  }
  for (const [label, key] of [['Skill Rating', 'skillRating'], ['Top Unit', 'topUnit'], ['Victory Points (VP)', 'victoryPoints'], ['Lab Level', 'labLevel'], ['Loot', 'loot'], ['Units in Last Save', 'unitCount'], ['Unit Level in Last Save', 'unitLevel'], ['Stats Source', 'statsSource'], ['Save Uploaded At', 'saveUploadedAt'], ['PvP Units Owned', 'pvpUnitsOwned'], ['PvP Wins', 'pvpWins'], ['PvP Losses', 'pvpLosses'], ['My Throne Room', 'throneRoom'], ['My Vault', 'vault'], ['My Quote', 'quote']]) {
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
    panel.append(element('p', 'Unavailable'));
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
    const response = await fetch('data.json');
    if (!response.ok) throw new Error(`Could not load data.json (HTTP ${response.status}).`);
    const data = await response.json();
    const players = validateData(data);
    content.append(element('p', data.description));
    const id = new URLSearchParams(location.search).get('player');
    if (id !== null) {
      const player = players.get(id);
      if (!player) throw new Error('Player not found. Return to the leaderboards and select a player.');
      renderProfile(content, data, player);
    } else {
      renderBoards(content, data, players);
    }
    status.remove();
  } catch (error) {
    content.replaceChildren();
    status.textContent = `Unable to display the site: ${error.message}`;
    status.setAttribute('role', 'alert');
  }
}

if (typeof document !== 'undefined') start();
if (typeof module !== 'undefined') module.exports = { validateData, renderBoards, renderProfile, start };
