'use strict';

const $ = id => document.getElementById(id);
let state = null;      // last state received from the server
let configKey = null;  // JSON of the last config, to know when the server-side config changed
const activeTab = {};  // replica id -> 'user' | 'rep'

// Everything that comes from the database or from the user goes through innerHTML below, so it must be
// escaped: otherwise a value like <img onerror=...> inserted with SQL would run script in this page.
const ENTITIES = {'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'};
const esc = v => String(v).replace(/[&<>"']/g, c => ENTITIES[c]);

function cell(v) {
  if (v === null || v === undefined) return '<span class="null">NULL</span>';
  if (typeof v === 'string') return esc(v);
  if (typeof v === 'boolean') return v ? '\u2713' : '';
  return esc(JSON.stringify(v));
}

// ---------------------------------------------------------------- server calls
async function api(path, body) {
  try {
    const opts = body === undefined ? {} : {
      method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)};
    const res = await fetch(path, opts);
    let data = null;
    try { data = await res.json(); } catch (_) { /* not JSON */ }
    if (!res.ok || !data) { showFatal((data && data.error) || ('HTTP ' + res.status)); return; }
    state = data;
    render();
  } catch (e) {
    showFatal('Cannot reach the dashboard server (' + e.message + '). Is it still running?');
  }
}

function showFatal(msg) {
  const b = $('banner');
  b.className = 'banner err';
  b.textContent = 'Request failed: ' + msg;
}

// ---------------------------------------------------------------- rendering helpers
function fillSelect(sel, items, wanted) {
  const keep = wanted !== undefined ? wanted : sel.value;
  sel.innerHTML = items.map(i => `<option value="${esc(i.value)}">${esc(i.label)}</option>`).join('');
  if (items.some(i => String(i.value) === String(keep))) sel.value = keep;
}

function table(columns, rows, rowClass) {
  const head = `<tr>${columns.map(c => `<th>${esc(c)}</th>`).join('')}</tr>`;
  const body = rows.length === 0
    ? `<tr class="empty"><td colspan="${columns.length}">(no rows)</td></tr>`
    : rows.map((r, i) => `<tr class="${rowClass ? rowClass(r, i) : ''}">${r.map(v => `<td>${cell(v)}</td>`).join('')}</tr>`).join('');
  return `<table><thead>${head}</thead><tbody>${body}</tbody></table>`;
}

function replicatedTable(rows) {
  const cols = ['relation', 'id', 'flag', 'marked deleted', 'in computed state', 'fields'];
  if (rows.length === 0) return table(cols, []);
  const body = rows.map(r => {
    const cls = r['marked deleted'] ? (r['in computed state'] ? 'deleted restored' : 'deleted')
                                    : (r['in computed state'] ? 'live' : 'hidden');
    return `<tr class="${cls}">
      <td>${esc(r.relation)}</td><td>${esc(r.id)}</td><td class="num">${esc(r.flag)}</td>
      <td>${r['marked deleted'] ? '\u2713' : ''}</td><td>${r['in computed state'] ? '\u2713' : ''}</td>
      <td class="fields">${esc(r.fields)}</td></tr>`;
  }).join('');
  return `<table><thead><tr>${cols.map(c => `<th>${esc(c)}</th>`).join('')}</tr></thead><tbody>${body}</tbody></table>`;
}

function replicaCard(r) {
  const tab = activeTab[r.id] || 'user';
  const st = r.txn_stats || {};
  const pill = `txns ${st.transactions || 0} \u00b7 multi-tuple ${st.multi_tuple_transactions || 0} \u00b7 partial ${st.partial_transactions || 0}`;
  let body;
  if (tab === 'user') {
    body = state.schema.relations.map(rel => {
      const t = r.tables[rel.name];
      return `<h4>${esc(rel.name)}</h4>` + table(t.columns, t.rows);
    }).join('');
  } else {
    body = '<p class="hint">Tuple id = labeled timestamp counter@replica. Odd flag = deleted. ' +
           'A deleted tuple can still be in the computed state when it is restored (abort semantics, amber).</p>' +
           replicatedTable(r.replicated);
  }
  const id = esc(r.id);
  return `<section class="replica">
    <header><h3>Replica ${id}</h3><span class="pill" title="transaction statistics of this replica">${esc(pill)}</span></header>
    <div class="tabs">
      <button data-id="${id}" data-tab="user" class="${tab === 'user' ? 'active' : ''}">User tables (computed state)</button>
      <button data-id="${id}" data-tab="rep" class="${tab === 'rep' ? 'active' : ''}">Replicated state (CRDT metadata)</button>
    </div>
    <div class="body">${body}</div></section>`;
}

function renderGrid() {
  $('grid').innerHTML = state.replicas.map(replicaCard).join('');
}

function updateScenarioDesc() {
  if (!state) return;
  const s = state.scenarios.find(x => String(x.index) === $('scenarioSelect').value);
  $('scenarioDesc').textContent = s ? s.description : '';
}

// ---------------------------------------------------------------- render everything
function render() {
  const cfg = state.config;
  const ids = cfg.replicas;

  // only overwrite the inputs when the server-side configuration really changed (don't eat what the user is typing)
  const key = JSON.stringify(cfg);
  const cfgChanged = key !== configKey;
  configKey = key;
  if (cfgChanged) {
    $('idsInput').value = ids.join(',');
    $('atomicChk').checked = cfg.atomic;
  }
  fillSelect($('schemaSelect'), state.schemas.map(s => ({value: s.key, label: s.label})), cfgChanged ? cfg.schema : undefined);

  const reps = ids.map(i => ({value: i, label: i}));
  fillSelect($('targetSelect'), reps);
  fillSelect($('fromSelect'), reps);
  fillSelect($('toSelect'), reps);
  if ($('fromSelect').value === $('toSelect').value) {
    const other = ids.find(i => i !== $('fromSelect').value);
    if (other) $('toSelect').value = other;
  }

  fillSelect($('exampleSelect'),
    [{value: '', label: 'Insert an example\u2026'}].concat(state.examples.map((e, i) => ({value: i, label: e.label}))), '');

  $('scenarioSection').hidden = state.scenarios.length === 0;
  fillSelect($('scenarioSelect'), state.scenarios.map(s => ({value: s.index, label: s.name})));
  updateScenarioDesc();

  $('schemaBox').innerHTML = state.schema.relations.map(r => {
    const cols = r.columns.slice(1).map(c => {
      const fk = r.foreign_keys.find(f => f.field === c);
      if (fk) return `${esc(c)} \u2192 ${esc(fk.ref)} (${esc(fk.on_delete)})`;
      return esc(c) + (r.unique.includes(c) ? ' UNIQUE' : '');
    }).join(', ');
    return `<div><code>${esc(r.name)}</code>(${cols})</div>`;
  }).join('');

  const banner = $('banner');
  if (state.converged) {
    banner.className = 'banner ok';
    banner.textContent = `Replicas converged: identical replicated state and identical computed state (${ids.length} replicas).`;
  } else {
    banner.className = 'banner warn';
    banner.textContent = 'Replicas differ (changes not yet exchanged). Use the sync buttons to exchange them.';
  }

  renderGrid();

  const rb = $('resultBox');
  if (state.result) {
    const r = state.result;
    rb.innerHTML = `<p class="title">Result on replica ${esc(r.replica)} \u2014 ${r.rows.length} row(s)` +
      `${r.truncated ? ' (first 200 shown)' : ''}</p>` + table(r.columns, r.rows);
  } else {
    rb.innerHTML = '';
  }

  $('logBox').innerHTML = state.logs.length === 0 ? '<p class="muted">Nothing yet.</p>'
    : state.logs.map(l => `<div class="log-item ${l.error ? 'err' : ''}">${esc(l.msg)}</div>`).join('');
}

// ---------------------------------------------------------------- events
function runSql() {
  api('/api/sql', {target: $('targetSelect').value, sql: $('sqlInput').value, transaction: $('txnChk').checked});
}
const syncBody = mode => ({mode, from: $('fromSelect').value, to: $('toSelect').value});

$('applyBtn').onclick = () => api('/api/config', {
  replicas: $('idsInput').value, schema: $('schemaSelect').value, atomic: $('atomicChk').checked});
$('addBtn').onclick = () => api('/api/replica', {});
$('resetBtn').onclick = () => api('/api/reset', {});
$('loadBtn').onclick = () => {
  const v = parseInt($('scenarioSelect').value, 10);
  api('/api/scenario', {index: Number.isNaN(v) ? -1 : v});
};
$('runBtn').onclick = runSql;
$('pushBtn').onclick = () => api('/api/sync', syncBody('push'));
$('bothBtn').onclick = () => api('/api/sync', syncBody('both'));
$('allBtn').onclick = () => api('/api/sync', {mode: 'all'});
$('scenarioSelect').onchange = updateScenarioDesc;
$('sqlInput').addEventListener('keydown', e => {
  if ((e.ctrlKey || e.metaKey) && e.key === 'Enter') { e.preventDefault(); runSql(); }
});
$('idsInput').addEventListener('keydown', e => { if (e.key === 'Enter') $('applyBtn').click(); });
$('exampleSelect').onchange = () => {
  const i = parseInt($('exampleSelect').value, 10);
  if (state && !Number.isNaN(i)) $('sqlInput').value = state.examples[i].sql;
  $('exampleSelect').value = '';
  $('sqlInput').focus();
};
$('grid').addEventListener('click', e => {
  const b = e.target.closest('button[data-tab]');
  if (!b) return;
  activeTab[b.dataset.id] = b.dataset.tab;
  renderGrid();
});

api('/api/state');
