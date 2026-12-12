// The single page served by litefs_dashboard.  It is deliberately dependency
// free: plain HTML, CSS and fetch(), no external resources, so it also works on
// a machine without internet access.
#pragma once

#include <string_view>

namespace litefs::apps {

inline constexpr std::string_view kDashboardPage = R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>litefs 观测台</title>
<style>
:root {
  --bg: #0f1115; --panel: #171a21; --line: #262b36; --text: #e6e9ef;
  --dim: #8b93a7; --accent: #4da3ff; --good: #5ad19a; --warn: #ffb454; --bad: #ff6b6b;
}
* { box-sizing: border-box; }
body {
  margin: 0; background: var(--bg); color: var(--text);
  font: 13px/1.5 ui-sans-serif, system-ui, "Segoe UI", "PingFang SC", "Microsoft YaHei", sans-serif;
}
header {
  display: flex; align-items: center; gap: 16px; flex-wrap: wrap;
  padding: 12px 20px; border-bottom: 1px solid var(--line);
  position: sticky; top: 0; background: var(--bg); z-index: 2;
}
h1 { font-size: 15px; margin: 0; letter-spacing: .02em; }
h2 { font-size: 13px; margin: 0 0 8px; color: var(--accent); }
h3 { font-size: 12px; margin: 14px 0 6px; color: var(--dim); font-weight: 600; }
main { padding: 16px 20px 40px; }
.dirs { color: var(--dim); font-size: 12px; }
.spacer { flex: 1; }
.cards { display: grid; grid-template-columns: repeat(auto-fit, minmax(150px, 1fr)); gap: 10px; margin-bottom: 16px; }
.card { background: var(--panel); border: 1px solid var(--line); border-radius: 8px; padding: 10px 12px; }
.card .label { color: var(--dim); font-size: 11px; }
.card .value { font-size: 18px; font-variant-numeric: tabular-nums; }
.card .sub { color: var(--dim); font-size: 11px; }
.grid { display: grid; grid-template-columns: 1fr 1fr; gap: 16px; align-items: start; }
@media (max-width: 1100px) { .grid { grid-template-columns: 1fr; } }
.panel { background: var(--panel); border: 1px solid var(--line); border-radius: 8px; padding: 12px 14px; margin-bottom: 16px; }
table { width: 100%; border-collapse: collapse; font-variant-numeric: tabular-nums; }
th, td { text-align: left; padding: 4px 8px; border-bottom: 1px solid var(--line); white-space: nowrap; }
th { color: var(--dim); font-weight: 600; font-size: 11px; text-transform: uppercase; letter-spacing: .04em; }
td.num, th.num { text-align: right; }
tbody tr:hover { background: #1d222b; }
tr.clickable { cursor: pointer; }
code, .mono { font-family: ui-monospace, SFMono-Regular, Menlo, monospace; font-size: 12px; }
.row { display: flex; gap: 8px; align-items: center; flex-wrap: wrap; margin-bottom: 8px; }
button, select, input {
  background: #1d222b; color: var(--text); border: 1px solid var(--line);
  border-radius: 6px; padding: 4px 10px; font: inherit;
}
button { cursor: pointer; }
button:hover { border-color: var(--accent); }
input { min-width: 220px; }
.pager { display: flex; gap: 8px; align-items: center; color: var(--dim); font-size: 12px; margin-top: 8px; }
.badge { border-radius: 4px; padding: 1px 6px; font-size: 11px; }
.badge.good { background: rgba(90,209,154,.15); color: var(--good); }
.badge.warn { background: rgba(255,180,84,.15); color: var(--warn); }
.badge.bad { background: rgba(255,107,107,.15); color: var(--bad); }
.bars { display: flex; align-items: flex-end; gap: 1px; height: 70px; padding-top: 6px; }
.bars div { flex: 1; background: var(--accent); min-height: 2px; opacity: .75; }
.bars div:hover { opacity: 1; }
.empty { color: var(--dim); padding: 6px 2px; }
#status { color: var(--dim); font-size: 12px; }
</style>
</head>
<body>
<header>
  <h1>litefs 观测台</h1>
  <span class="dirs" id="dirs"></span>
  <span class="spacer"></span>
  <label>刷新
    <select id="refresh">
      <option value="1000">1 秒</option>
      <option value="2000" selected>2 秒</option>
      <option value="5000">5 秒</option>
      <option value="0">暂停</option>
    </select>
  </label>
  <button id="verify">校验全部 chunk</button>
  <span id="status"></span>
</header>
<main>
  <div class="cards" id="cards"></div>
  <div class="grid">
    <div>
      <section class="panel">
        <h2>元数据面 · 事务型 KV</h2>
        <table id="kv"></table>
        <h3>目录浏览</h3>
        <div class="row">
          <input id="path" value="/" spellcheck="false">
          <button id="go">跳转</button>
          <button id="up">上一级</button>
        </div>
        <table id="dir"></table>
        <h3>inode 列表</h3>
        <table id="inodes"></table>
        <div class="pager">
          <button id="inodePrev">上一页</button>
          <button id="inodeNext">下一页</button>
          <span id="inodeInfo"></span>
        </div>
        <h3>原始 KV 抽样</h3>
        <div class="row">
          <select id="prefix">
            <option value="INOD">INOD（inode 记录）</option>
            <option value="DENT">DENT（目录项）</option>
            <option value="SUPR">SUPR（超级块）</option>
          </select>
          <button id="reloadKeys">重新读取</button>
        </div>
        <table id="keys"></table>
      </section>
    </div>
    <div>
      <section class="panel">
        <h2>存储面 · chunk</h2>
        <table id="storage"></table>
        <h3>分片分布（256 个 shard 目录）</h3>
        <div class="bars" id="shards"></div>
        <h3>chunk 列表</h3>
        <div class="row">
          <input id="chunkInode" placeholder="按 inode 过滤" spellcheck="false">
          <button id="chunkFilter">过滤</button>
          <button id="chunkClear">清除</button>
        </div>
        <table id="chunks"></table>
        <div class="pager">
          <button id="chunkPrev">上一页</button>
          <button id="chunkNext">下一页</button>
          <span id="chunkInfo"></span>
        </div>
        <h3>校验</h3>
        <div id="verifyResult" class="empty">点击右上角“校验全部 chunk”逐块校验 CRC32C。</div>
      </section>
    </div>
  </div>
</main>
<script>
const state = {
  path: '/', inodeOffset: 0, inodeLimit: 25, chunkOffset: 0, chunkLimit: 25,
  chunkInode: '', prefix: 'INOD', timer: null, busy: false,
};

const $ = (id) => document.getElementById(id);
const esc = (text) => String(text).replace(/[&<>"']/g, (c) =>
  ({'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'}[c]));
const fmtInt = (n) => Number(n || 0).toLocaleString();
const fmtBytes = (n) => {
  const units = ['B', 'KiB', 'MiB', 'GiB', 'TiB'];
  let value = Number(n || 0), unit = 0;
  while (value >= 1024 && unit + 1 < units.length) { value /= 1024; unit++; }
  return (unit === 0 ? value.toFixed(0) : value.toFixed(1)) + ' ' + units[unit];
};
const fmtTime = (ns) => (ns ? new Date(Number(ns) / 1e6).toLocaleString() : '-');
const short = (text, keep = 14) => {
  const s = String(text || '');
  return s.length <= keep * 2 ? s : s.slice(0, keep) + '…' + s.slice(-6);
};

async function api(path) {
  const response = await fetch(path, {cache: 'no-store'});
  return await response.json();
}

function table(id, columns, rows) {
  const head = columns.map((c) => `<th class="${c.num ? 'num' : ''}">${esc(c.title)}</th>`).join('');
  const body = rows.map((row) => {
    const cells = columns.map((c) => `<td class="${c.num ? 'num' : ''}">${c.render(row)}</td>`).join('');
    const attrs = row._click ? ` class="clickable" data-click="${esc(row._click)}"` : '';
    return `<tr${attrs}>${cells}</tr>`;
  }).join('');
  $(id).innerHTML = `<thead><tr>${head}</tr></thead><tbody>${body}</tbody>`;
}

function renderCards(s) {
  const meta = s.meta, inodes = s.inodes, storage = s.storage, capacity = s.capacity;
  const used = capacity.total_bytes ? (storage.physical_bytes / capacity.total_bytes) : 0;
  const cards = [
    ['元数据版本', fmtInt(meta.version), `WAL ${fmtBytes(meta.wal_bytes)}`],
    ['活跃 key', fmtInt(meta.live_keys), `本进程 ${fmtInt(meta.commits)} 次提交 / ${fmtInt(meta.conflicts)} 次冲突`],
    ['inode', fmtInt(inodes.total), `${fmtInt(inodes.directory)} 目录 · ${fmtInt(inodes.regular)} 文件`],
    ['文件数据量', fmtBytes(inodes.bytes), inodes.truncated ? '扫描已截断' : '逻辑长度合计'],
    ['chunk', fmtInt(storage.chunks), `${fmtInt(storage.files)} 个 chunk 文件`],
    ['磁盘占用', fmtBytes(storage.physical_bytes), `逻辑 ${fmtBytes(storage.logical_bytes)}`],
    ['容量', fmtBytes(capacity.total_bytes), `已用 ${(used * 100).toFixed(2)}% · 空闲 ${fmtBytes(capacity.free_bytes)}`],
  ];
  $('cards').innerHTML = cards.map(([label, value, sub]) =>
    `<div class="card"><div class="label">${esc(label)}</div>` +
    `<div class="value">${esc(value)}</div><div class="sub">${esc(sub)}</div></div>`).join('');
  $('dirs').textContent = `${meta.directory}  ·  ${storage.directory}`;
}

function renderKv(s) {
  const rows = [
    ['版本 (last version)', fmtInt(s.meta.version)],
    ['活跃 key', fmtInt(s.meta.live_keys)],
    ['提交 / 冲突（本进程）', `${fmtInt(s.meta.commits)} / ${fmtInt(s.meta.conflicts)}`],
    ['checkpoint 次数（本进程）', fmtInt(s.meta.checkpoints)],
    ['WAL 大小', fmtBytes(s.meta.wal_bytes)],
    ['孤儿 inode', fmtInt(s.inodes.orphans)],
  ];
  $('kv').innerHTML = '<tbody>' + rows.map(([k, v]) =>
    `<tr><td>${esc(k)}</td><td class="num">${esc(v)}</td></tr>`).join('') + '</tbody>';
}

function renderStorage(s) {
  const rows = [
    ['chunk 大小 / 块大小', `${fmtBytes(s.storage.chunk_size)} / ${fmtBytes(s.storage.block_size)}`],
    ['chunk 数量', fmtInt(s.storage.chunks)],
    ['逻辑数据量', fmtBytes(s.storage.logical_bytes)],
    ['磁盘占用', fmtBytes(s.storage.physical_bytes)],
  ];
  $('storage').innerHTML = '<tbody>' + rows.map(([k, v]) =>
    `<tr><td>${esc(k)}</td><td class="num">${esc(v)}</td></tr>`).join('') + '</tbody>';

  const counts = s.shards || [];
  const max = Math.max(1, ...counts);
  $('shards').innerHTML = counts.map((count, index) => {
    const height = Math.max(2, Math.round((count / max) * 64));
    const name = index.toString(16).padStart(2, '0');
    return `<div style="height:${height}px" title="shard ${name}: ${fmtInt(count)} 个文件"></div>`;
  }).join('');
}

async function loadDir() {
  const data = await api('/api/dir?path=' + encodeURIComponent(state.path));
  if (data.error) {
    $('dir').innerHTML = `<tbody><tr><td class="empty">${esc(data.error)}</td></tr></tbody>`;
    return;
  }
  const rows = data.entries.map((entry) => ({
    ...entry,
    _click: entry.type === 'directory' ? state.path.replace(/\/$/, '') + '/' + entry.name : '',
  }));
  table('dir', [
    {title: '名称', render: (r) => esc(r.name)},
    {title: '类型', render: (r) => esc(r.type)},
    {title: 'inode', num: true, render: (r) => fmtInt(r.ino)},
  ], rows);
  $('path').value = state.path;
}

async function loadInodes() {
  const data = await api(`/api/inodes?offset=${state.inodeOffset}&limit=${state.inodeLimit}`);
  table('inodes', [
    {title: 'inode', num: true, render: (r) => fmtInt(r.id)},
    {title: '类型', render: (r) => esc(r.type)},
    {title: '模式', render: (r) => `<span class="mono">${esc(r.mode)}</span>`},
    {title: '链接', num: true, render: (r) => fmtInt(r.nlink)},
    {title: '大小', num: true, render: (r) => fmtBytes(r.size)},
    {title: '修改时间', render: (r) => esc(fmtTime(r.mtime_ns))},
    {title: '标记', render: (r) => (r.orphan ? '<span class="badge warn">孤儿</span>' : '')},
  ], data.items || []);
  $('inodeInfo').textContent =
    `${fmtInt(data.offset + 1)}–${fmtInt(Math.min(data.offset + data.limit, data.total))} / ${fmtInt(data.total)}`;
}

async function loadChunks() {
  const filter = state.chunkInode ? `&inode=${encodeURIComponent(state.chunkInode)}` : '';
  const data = await api(`/api/chunks?offset=${state.chunkOffset}&limit=${state.chunkLimit}${filter}`);
  table('chunks', [
    {title: 'chunk id', render: (r) => `<span class="mono" title="${esc(r.id)}">${esc(short(r.id))}</span>`},
    {title: 'inode', num: true, render: (r) => fmtInt(r.inode)},
    {title: '序号', num: true, render: (r) => fmtInt(r.index)},
    {title: '长度', num: true, render: (r) => fmtBytes(r.length)},
    {title: '容量', num: true, render: (r) => fmtBytes(r.capacity)},
    {title: '磁盘', num: true, render: (r) => fmtBytes(r.physical)},
    {title: 'shard', render: (r) => `<span class="mono">${esc(r.shard)}</span>`},
  ], data.items || []);
  $('chunkInfo').textContent =
    `${fmtInt(data.offset + 1)}–${fmtInt(Math.min(data.offset + data.limit, data.total))} / ${fmtInt(data.total)}`;
}

async function loadKeys() {
  const data = await api(`/api/keys?prefix=${state.prefix}&limit=25`);
  table('keys', [
    {title: 'key', render: (r) => `<span class="mono" title="${esc(r.key_hex)}">${esc(short(r.key_text, 20))}</span>`},
    {title: '值大小', num: true, render: (r) => fmtInt(r.value_bytes)},
    {title: '解码', render: (r) => esc(r.decoded || '')},
  ], data.items || []);
}

async function verify() {
  $('verifyResult').textContent = '校验中…';
  const data = await api('/api/verify');
  if (data.error) { $('verifyResult').textContent = data.error; return; }
  const badge = data.failed === 0
    ? '<span class="badge good">全部通过</span>'
    : `<span class="badge bad">${fmtInt(data.failed)} 个失败</span>`;
  const failures = (data.failures || []).map((f) =>
    `<div class="mono">${esc(f.id)} — ${esc(f.error)}</div>`).join('');
  $('verifyResult').innerHTML =
    `${badge} 已校验 ${fmtInt(data.checked)} 个 chunk，用时 ${fmtInt(data.elapsed_ms)} ms。${failures}`;
}

async function refresh() {
  if (state.busy) { return; }
  state.busy = true;
  try {
    const summary = await api('/api/summary');
    if (summary.error) { $('status').textContent = summary.error; return; }
    renderCards(summary);
    renderKv(summary);
    renderStorage(summary);
    await Promise.all([loadDir(), loadInodes(), loadChunks(), loadKeys()]);
    $('status').textContent = '更新于 ' + new Date().toLocaleTimeString();
  } catch (error) {
    $('status').textContent = '请求失败: ' + error;
  } finally {
    state.busy = false;
  }
}

function schedule() {
  if (state.timer) { clearInterval(state.timer); state.timer = null; }
  const interval = Number($('refresh').value);
  if (interval > 0) { state.timer = setInterval(refresh, interval); }
}

document.addEventListener('click', (event) => {
  const row = event.target.closest('tr[data-click]');
  if (!row) { return; }
  const target = row.getAttribute('data-click');
  if (target) { state.path = target; loadDir(); }
});
$('go').onclick = () => { state.path = $('path').value || '/'; loadDir(); };
$('up').onclick = () => {
  const path = state.path.replace(/\/$/, '');
  const cut = path.lastIndexOf('/');
  state.path = cut <= 0 ? '/' : path.slice(0, cut);
  loadDir();
};
$('inodePrev').onclick = () => { state.inodeOffset = Math.max(0, state.inodeOffset - state.inodeLimit); loadInodes(); };
$('inodeNext').onclick = () => { state.inodeOffset += state.inodeLimit; loadInodes(); };
$('chunkPrev').onclick = () => { state.chunkOffset = Math.max(0, state.chunkOffset - state.chunkLimit); loadChunks(); };
$('chunkNext').onclick = () => { state.chunkOffset += state.chunkLimit; loadChunks(); };
$('chunkFilter').onclick = () => { state.chunkInode = $('chunkInode').value.trim(); state.chunkOffset = 0; loadChunks(); };
$('chunkClear').onclick = () => { $('chunkInode').value = ''; state.chunkInode = ''; state.chunkOffset = 0; loadChunks(); };
$('prefix').onchange = () => { state.prefix = $('prefix').value; loadKeys(); };
$('reloadKeys').onclick = () => { state.prefix = $('prefix').value; loadKeys(); };
$('verify').onclick = verify;
$('refresh').onchange = schedule;
$('path').addEventListener('keydown', (event) => { if (event.key === 'Enter') { $('go').onclick(); } });

schedule();
refresh();
</script>
</body>
</html>
)HTML";

}  // namespace litefs::apps
