"use strict";

// ---------------------------------------------------------------- helpers

const $ = (id) => document.getElementById(id);
const NAME_RE = /^[A-Za-z0-9][A-Za-z0-9._-]{0,62}$/;
const validName = (s) => NAME_RE.test(s) && !/[.-]$/.test(s);

function esc(value) {
  return String(value == null ? "" : value).replace(/[&<>"']/g, (c) => ({
    "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;",
  })[c]);
}

function toast(message, bad) {
  const el = $("toast");
  el.textContent = message;
  el.style.borderColor = bad ? "var(--bad)" : "var(--line)";
  el.style.display = "block";
  clearTimeout(el._timer);
  el._timer = setTimeout(() => { el.style.display = "none"; }, 4000);
}

function tokenValue() {
  return (localStorage.getItem("us_token") || "").trim();
}

async function api(method, path, body) {
  const token = tokenValue();
  const headers = token ? { Authorization: "Bearer " + token } : {};
  if (body !== undefined) headers["Content-Type"] = "application/json";
  const response = await fetch(path, {
    method,
    headers,
    body: body === undefined ? undefined : JSON.stringify(body),
  });
  const data = await response.json().catch(() => ({}));
  if (!response.ok) {
    const e = new Error(data.error || "HTTP " + response.status);
    e.code = data.code || "";
    e.hint = data.hint || "";
    e.status = response.status;
    if (response.status === 401) {
      $("btn-auth").classList.remove("authed");
      showAuth("daemon 拒绝了当前 token（服务重启换了 token，或还没填过）。");
    }
    throw e;
  }
  return data;
}

function describeError(prefix, e) {
  const text = prefix + ((e && e.message) ? e.message : String(e));
  return (e && e.hint) ? text + " — " + e.hint : text;
}

// ---------------------------------------------------------------- auth
//
// The daemon token is the only credential; it lives in this browser, not on
// the server. A 401 (daemon restarted with another token, or no token yet)
// opens a dialog instead of leaving the page stuck on "daemon 不可达".

let authDismissed = false;

function showAuth(message) {
  if (authDismissed || !$("auth").hidden) return;
  if (message) $("auth-msg").textContent = message;
  $("auth").hidden = false;
  const input = $("auth-token");
  if (!input.value) input.value = tokenValue();
  input.focus();
  input.select();
  $("st-daemon").textContent = "需要 token";
}

function hideAuth() {
  $("auth").hidden = true;
  setAuthError("");
}

function setAuthError(text) {
  const el = $("auth-error");
  el.textContent = text || "";
  el.hidden = !text;
}

function storeToken(value) {
  const token = (value || "").trim();
  if (token) localStorage.setItem("us_token", token);
  else localStorage.removeItem("us_token");
  $("auth-token").value = token;
  $("btn-auth").classList.toggle("authed", Boolean(token));
  authDismissed = false;
}

// The header no longer shows the token itself, only this entry point: it opens
// the same dialog the 401 path uses, so the value can be replaced or cleared
// at any time without waiting for a failed request.
function openAuthDialog() {
  authDismissed = false;
  if (!$("auth").hidden) { $("auth-token").focus(); return; }
  $("auth-msg").textContent = tokenValue()
    ? "更换 token：粘贴新的 token 后连接。"
    : "还没有 token。粘贴一个再连接。";
  $("auth-token").value = tokenValue();
  $("auth").hidden = false;
  $("auth-token").focus();
  $("auth-token").select();
}

async function authConnect() {
  const value = $("auth-token").value.trim();
  if (!value) return setAuthError("先粘贴 token。");
  const button = $("auth-connect");
  button.disabled = true;
  setAuthError("");
  try {
    const response = await fetch("/api/health", {
      headers: { Authorization: "Bearer " + value },
    });
    if (response.status === 401) {
      return setAuthError("daemon 拒绝了这个 token。StartService.bat 默认是 sk-test；" +
        "手工启动看启动输出里的 token 行。");
    }
    if (!response.ok) return setAuthError("daemon 返回 HTTP " + response.status);
    storeToken(value);
    hideAuth();
    toast("已连接");
    await refresh();
  } catch (e) {
    setAuthError("连不上 daemon：" + ((e && e.message) || e) +
      " —— 先确认 StartService.bat 已运行、7911 端口在听。");
  } finally {
    button.disabled = false;
  }
}

// One source of truth. The DOM is a projection of this object; only xterm owns
// its own subtree, which is created/destroyed explicitly in connectTerminal().
const state = {
  daemon: null,
  instances: [],
  selected: null,
  tab: "term",
  term: null,
  file: { path: "", entries: [], preview: null, error: "" },
  log: [],
  refreshed: null,
};

function current() {
  return state.instances.find((i) => i.uuid === state.selected) || null;
}

function nameOf(instance) {
  return instance && instance.label ? instance.label : "未命名";
}

// The daemon writes this while start() is still blocking the POST. The web
// panel polls /api/instances every 3s, so the label is a fact, not a guess.
function stageLabel(instance) {
  if (!instance || instance.actual !== "starting") return "";
  return ({
    preparing: "准备中",
    core_started: "core 已起",
    waiting_ready: "等 sshd",
  })[instance.stage] || "启动中";
}

function canStart(instance) {
  // orphan has a live core outside the daemon: starting it would bind the
  // same port twice. An unnamed row must be renamed before it can start.
  return ["stopped", "crashed", "failed"].includes(instance.actual) &&
    validName(instance.label || "");
}

// ---------------------------------------------------------------- context menu

let ctxMenu = null;

function closeCtxMenu() {
  if (ctxMenu) ctxMenu.remove();
  ctxMenu = null;
}

function showCtxMenu(x, y, items) {
  closeCtxMenu();
  const menu = document.createElement("div");
  menu.className = "ctxmenu";
  for (const [text, hint, run] of items) {
    const button = document.createElement("button");
    const label = document.createElement("span");
    label.textContent = text;
    const key = document.createElement("span");
    key.className = "k";
    key.textContent = hint;
    button.append(label, key);
    button.addEventListener("click", () => { closeCtxMenu(); run(); });
    menu.appendChild(button);
  }
  document.body.appendChild(menu);
  const rect = menu.getBoundingClientRect();
  menu.style.left = Math.max(8, Math.min(x, innerWidth - rect.width - 8)) + "px";
  menu.style.top = Math.max(8, Math.min(y, innerHeight - rect.height - 8)) + "px";
  ctxMenu = menu;
}

document.addEventListener("mousedown", (e) => {
  if (ctxMenu && !ctxMenu.contains(e.target)) closeCtxMenu();
}, true);
document.addEventListener("keydown", (e) => {
  if (e.key === "Escape") closeCtxMenu();
}, true);

// ---------------------------------------------------------------- terminal

const RETRY_DELAYS = [500, 1000, 2000, 3000, 5000];

function closeTerminal() {
  const t = state.term;
  if (!t) return;
  closeCtxMenu();
  if (t.timer) clearTimeout(t.timer);
  t.closed = true;
  try { if (t.ws) t.ws.close(); } catch (e) { /* already closed */ }
  try { t.term.dispose(); } catch (e) { /* already disposed */ }
  state.term = null;
}

function terminalNote(text) {
  const t = state.term;
  if (!t || t.note === text) return;
  t.note = text;
  t.term.write("\r\n\x1b[90m[" + text + "]\x1b[0m\r\n");
}

// The ssh endpoint only exists once the core is ready. The pane is created for
// the selection immediately, but the websocket waits for `ssh_ready`; polls
// call ensureTerminal() so a starting instance gets its terminal as soon as it
// is up, and a dropped socket retries with backoff instead of dying for good.
function ensureTerminal() {
  const instance = current();
  if (!instance) { closeTerminal(); return; }
  if (!state.term || state.term.ref !== instance.uuid) {
    connectTerminal(instance.uuid);
  }
  const t = state.term;
  if (!t || t.closed) return;
  if (!instance.ssh_ready) {
    if (t.ws) {
      try { t.ws.close(); } catch (e) { /* already closed */ }
      t.ws = null;
      t.connected = false;
      renderStatus();
    }
    terminalNote(instance.actual === "starting"
      ? "等待实例启动，sshd 就绪后自动连接"
      : "实例未运行，启动后自动连接");
    return;
  }
  if (t.ws && (t.ws.readyState === 0 || t.ws.readyState === 1)) return;
  if (t.timer) return;
  if (state.tab === "term") {
    try { t.fit.fit(); } catch (e) { /* pane hidden */ }
  }
  openSocket();
}

function openSocket() {
  const t = state.term;
  if (!t || t.closed) return;
  const instance = state.instances.find((i) => i.uuid === t.ref);
  if (!instance || !instance.ssh_ready) return;
  t.timer = null;
  const protocol = location.protocol === "https:" ? "wss" : "ws";
  const token = encodeURIComponent(tokenValue());
  const ws = new WebSocket(
    `${protocol}://${location.host}/ws/${encodeURIComponent(t.ref)}?token=${token}` +
    `&cols=${t.term.cols}&rows=${t.term.rows}`);
  ws.binaryType = "arraybuffer";
  t.ws = ws;
  t.note = "";
  ws.onmessage = (e) => {
    if (state.term === t && t.ws === ws) t.term.write(new Uint8Array(e.data));
  };
  ws.onopen = () => {
    if (state.term !== t || t.ws !== ws) return;
    t.connected = true;
    t.retry = 0;
    renderStatus();
  };
  ws.onclose = () => {
    if (state.term !== t || t.closed || t.ws !== ws) return;
    t.connected = false;
    t.ws = null;
    renderStatus();
    if (!$("auth").hidden || !tokenValue()) {
      // Re-authentication is pending; polling is paused too. The next
      // successful refresh calls ensureTerminal(), which reconnects.
      terminalNote("等待 token");
      return;
    }
    const now = state.instances.find((i) => i.uuid === t.ref);
    if (!now || !now.ssh_ready) {
      terminalNote("连接已关闭");
      return;
    }
    const delay = RETRY_DELAYS[Math.min(t.retry, RETRY_DELAYS.length - 1)];
    t.retry += 1;
    terminalNote(`连接断开，${(delay / 1000).toFixed(delay % 1000 ? 1 : 0)}s 后重连` +
      `（第 ${t.retry} 次）`);
    t.timer = setTimeout(() => { t.timer = null; openSocket(); }, delay);
  };
  ws.onerror = () => { if (state.term === t) terminalNote("连接错误"); };
}

function connectTerminal(ref) {
  closeTerminal();
  const term = new Terminal({ cursorBlink: true, fontFamily: "Consolas, monospace" });
  const fit = new FitAddon.FitAddon();
  term.loadAddon(fit);
  term.open($("term"));
  fit.fit();
  state.term = {
    ref, term, fit, ws: null, connected: false,
    retry: 0, timer: null, closed: false, note: "",
  };
  term.onData((data) => {
    const t = state.term;
    if (t && t.ws && t.ws.readyState === 1) {
      t.ws.send(new TextEncoder().encode(data));
    }
  });

  term.attachCustomKeyEventHandler((ev) => {
    if (ev.type !== "keydown" || ev.altKey || ev.metaKey) return true;
    if (ev.ctrlKey && ev.code === "KeyC" && (ev.shiftKey || term.hasSelection())) {
      copyText(term.getSelection());
      return false;
    }
    if (ev.ctrlKey && !ev.shiftKey && ev.code === "KeyV") return false;
    return true;
  });

  term.focus();
}

// Clipboard helpers live at module scope: the #term element is reused by every
// selection, so a per-connect contextmenu listener would pile up and keep stale
// terminals alive.
function copyText(text) {
  if (!text) return;
  if (!navigator.clipboard || !navigator.clipboard.writeText) {
    toast("此浏览器不提供剪贴板写入", true);
    return;
  }
  navigator.clipboard.writeText(text)
    .catch(() => toast("复制失败：浏览器拒绝写剪贴板", true));
}

function pasteIntoTerm() {
  const t = state.term;
  if (!t) return;
  if (!navigator.clipboard || !navigator.clipboard.readText) {
    toast("此浏览器不提供剪贴板读取，请用 Ctrl+V", true);
    return;
  }
  navigator.clipboard.readText()
    .then((text) => { if (text) { t.term.paste(text); t.term.focus(); } })
    .catch(() => toast("剪贴板读取被拒绝，请用 Ctrl+V / Ctrl+Shift+V", true));
}

$("term").addEventListener("contextmenu", (e) => {
  const t = state.term;
  if (!t) return;
  e.preventDefault();
  const selection = t.term.getSelection();
  showCtxMenu(e.clientX, e.clientY, [
    ["复制", "Ctrl+Shift+C", () => {
      if (selection) copyText(selection); else toast("没有选中内容");
    }],
    ["粘贴", "Ctrl+V", pasteIntoTerm],
    ["全选", "", () => t.term.selectAll()],
  ]);
});

function fitTerminal() {
  if (state.term && state.tab === "term") {
    try { state.term.fit.fit(); } catch (e) { /* container hidden */ }
  }
}

// ---------------------------------------------------------------- data tab

function renderFiles() {
  $("fs-path").textContent = "/" + state.file.path;
  const list = $("fs-list");
  if (state.file.error) {
    list.innerHTML = `<div class="empty">${esc(state.file.error)}</div>`;
    return;
  }
  list.innerHTML = state.file.entries.length ? state.file.entries.map((entry) => `
    <div class="fentry" data-action="fs-open" data-kind="${esc(entry.type)}"
         data-path="${esc(entry.path)}">
      <span class="kind">${entry.type === "dir" ? "▸" : "·"}</span>
      <span>${esc(entry.name)}</span>
      <span class="size">${entry.type === "dir" ? "" : entry.size}</span>
    </div>`).join("") : `<div class="empty">（空目录）</div>`;
  renderPreview();
}

function renderPreview() {
  const el = $("fs-preview");
  const preview = state.file.preview;
  if (!preview) {
    el.innerHTML = `<div class="empty">选择文件查看内容</div>`;
    return;
  }
  if (preview.error) {
    el.innerHTML = `<div class="empty">${esc(preview.error)}</div>`;
    return;
  }
  const body = preview.binary
    ? "（二进制文件，请下载查看）"
    : preview.text + (preview.truncated ? "\n…（预览已截断）" : "");
  el.innerHTML = `<div class="hint">${esc(preview.path)} · ${preview.size} 字节</div>` +
    `<button data-action="fs-download" data-path="${esc(preview.path)}">下载</button>` +
    `<pre>${esc(body)}</pre>`;
}

async function loadFiles(path) {
  const ref = state.selected;
  if (ref === null) return;
  state.file.path = path || "";
  try {
    const data = await api("GET",
      `/api/instances/${ref}/fs?path=${encodeURIComponent(state.file.path)}`);
    state.file.entries = data.entries || [];
    state.file.error = "";
  } catch (e) {
    state.file.entries = [];
    state.file.error = describeError("读取失败：", e);
  }
  renderFiles();
}

async function previewFile(path) {
  const ref = state.selected;
  if (ref === null) return;
  try {
    const data = await api("GET",
      `/api/instances/${ref}/fs/file?path=${encodeURIComponent(path)}`);
    state.file.preview = { path, ...data };
  } catch (e) {
    state.file.preview = { path, error: describeError("预览失败：", e) };
  }
  renderPreview();
}

async function downloadFile(path) {
  const ref = state.selected;
  if (ref === null) return;
  const token = tokenValue();
  const headers = token ? { Authorization: "Bearer " + token } : {};
  try {
    const response = await fetch(
      `/api/instances/${ref}/fs/file?path=${encodeURIComponent(path)}&raw=1`,
      { headers });
    if (response.status === 401) {
      showAuth("下载被拒绝：token 无效。");
      return;
    }
    if (!response.ok) throw new Error("HTTP " + response.status);
    const url = URL.createObjectURL(await response.blob());
    const anchor = document.createElement("a");
    anchor.href = url;
    anchor.download = path.split("/").pop() || "file";
    document.body.appendChild(anchor);
    anchor.click();
    anchor.remove();
    setTimeout(() => URL.revokeObjectURL(url), 1000);
  } catch (e) {
    toast(describeError("下载失败：", e), true);
  }
}

// ---------------------------------------------------------------- rendering

function renderList() {
  const el = $("instance-list");
  $("list-count").textContent = state.instances.length
    ? `(${state.instances.length})` : "";
  if (!state.instances.length) {
    el.innerHTML = `<div class="empty">没有实例</div>`;
    return;
  }
  el.innerHTML = state.instances.map((i) => `
    <div class="inst ${i.uuid === state.selected ? "selected" : ""}"
         data-action="select" data-uuid="${esc(i.uuid)}">
      <span class="dot ${esc(i.actual)}"></span>
      <span class="name">${esc(nameOf(i))}</span>
      <span class="port">${i.port}</span>
      <span class="stage">${esc(stageLabel(i))}</span>
    </div>`).join("");
}

function renderActions() {
  const i = current();
  $("btn-start").disabled = !i || !canStart(i);
  $("btn-stop").disabled = !i ||
    !["running", "starting", "orphan"].includes(i.actual);
  $("btn-delete").disabled = !i;
}

function renderProps() {
  // Do not replace the field while the user is typing a new name.
  if (document.activeElement && document.activeElement.id === "prop-name") return;
  const i = current();
  if (!i) {
    $("props").innerHTML = `<div class="hint">选中实例后显示属性</div>`;
    return;
  }
  const rows = [
    ["名字", `<input id="prop-name" value="${esc(i.label || "")}">
              <button data-action="rename">改名</button>`],
    ["UUID", esc(i.uuid || "-")],
    ["端口", String(i.port)],
    ["状态", esc(i.actual)],
    ["阶段", esc(stageLabel(i) || i.stage || "-")],
    ["期望", esc(i.desired)],
    ["数据卷", esc(i.data || "-")],
    ["启动时间", esc(i.started_at || "-")],
    ["TCP", i.tcp ? "●" : "·"],
    ["SSH", i.ssh_ready ? "就绪" : "-"],
  ];
  $("props").innerHTML = rows.map(([k, v]) =>
    `<div class="prop"><div class="k">${k}</div><div class="v">${v}</div></div>`
  ).join("") + `<div class="hint">改名只影响名字与下次启动的 hostname；` +
    `数据卷目录保持不变。</div>`;
}

function renderTabs() {
  for (const button of document.querySelectorAll("#tabs button")) {
    button.classList.toggle("active", button.dataset.tab === state.tab);
  }
  $("panel-term").hidden = state.tab !== "term";
  $("panel-data").hidden = state.tab !== "data";
  $("panel-log").hidden = state.tab !== "log";
  renderFiles();
  renderLog();
}

function renderLog() {
  $("log-body").textContent = state.log.join("\n") || "（日志为空）";
}

function renderStatus() {
  const daemon = state.daemon;
  const release = daemon ? String(daemon.release).split(/[\\/]/).pop() : "";
  $("st-daemon").textContent = daemon
    ? `daemon ${daemon.version} · ${release}` : "daemon 不可达";
  const running = state.instances.filter((i) => i.actual === "running").length;
  const selected = current();
  $("st-instance").textContent = selected
    ? `${nameOf(selected)}:${selected.port} · 运行 ${running}/${state.instances.length}`
    : `运行 ${running}/${state.instances.length}`;
  const starting = state.instances.filter((i) => i.actual === "starting");
  const failed = state.instances.filter((i) => i.actual === "failed").length;
  $("st-stage").textContent = starting.length
    ? `${nameOf(starting[0])}: ${stageLabel(starting[0])}…`
    : (failed ? `${failed} 个失败实例` : "");
  if (state.term) {
    const phase = state.term.connected ? "已连接"
      : (!selected || !selected.ssh_ready ? "等待启动" : "连接中");
    $("st-term").textContent = `终端 ${state.term.ref.slice(0, 8)} ${phase}`;
  } else {
    $("st-term").textContent = "终端未连接";
  }
  $("st-time").textContent = state.refreshed
    ? `刷新 ${state.refreshed}` : "";
}

function render() {
  renderList();
  renderActions();
  renderProps();
  renderTabs();
  renderStatus();
}

// ---------------------------------------------------------------- loading

async function refresh() {
  // While the token dialog is open there is nothing to poll: every request
  // would answer 401 and only add noise to the daemon log.
  if (!$("auth").hidden) return;
  try {
    const [healthData, instanceData] = await Promise.all([
      api("GET", "/api/health"),
      api("GET", "/api/instances"),
    ]);
    state.daemon = healthData;
    state.instances = instanceData.instances || [];
    if (state.selected !== null &&
        !state.instances.some((i) => i.uuid === state.selected)) {
      closeTerminal();
      state.selected = null;
      state.file = { path: "", entries: [], preview: null, error: "" };
      state.log = [];
    }
    state.refreshed = new Date().toLocaleTimeString();
    ensureTerminal();
    render();
    if (state.tab === "data" && state.selected !== null) loadFiles(state.file.path);
    if (state.tab === "log" && state.selected !== null) loadLog();
  } catch (e) {
    state.daemon = null;
    $("st-daemon").textContent = (e && e.status === 401)
      ? "需要 token" : describeError("daemon 不可达：", e);
    $("st-stage").textContent = "";
  }
}

async function loadLog() {
  const ref = state.selected;
  if (ref === null) return;
  try {
    const data = await api("GET", `/api/instances/${ref}/log?tail=200`);
    state.log = data.log || [];
  } catch (e) {
    state.log = [describeError("日志读取失败：", e)];
  }
  renderLog();
}

function selectInstance(ref) {
  if (state.selected === ref) return;
  state.selected = ref;
  state.file = { path: "", entries: [], preview: null, error: "" };
  state.log = [];
  closeTerminal();
  ensureTerminal();
  render();
  if (state.tab === "data" && ref !== null) loadFiles("");
  if (state.tab === "log" && ref !== null) loadLog();
}

function switchTab(tab) {
  state.tab = tab;
  render();
  if (tab === "term") requestAnimationFrame(fitTerminal);
  if (tab === "data" && state.selected !== null) loadFiles(state.file.path);
  if (tab === "log" && state.selected !== null) loadLog();
}

// ---------------------------------------------------------------- actions

async function createInstance() {
  const name = $("new-name").value.trim();
  if (!validName(name)) {
    toast("名字必填：1-63 位字母、数字、. _ -，首尾不能是 . 或 -", true);
    return;
  }
  const data = $("new-data").value.trim() || null;
  try {
    const result = await api("POST", "/api/instances", { name, data });
    if (result.actual === "failed") {
      const f = result.failure || {};
      toast("启动失败：" + (f.message || name + " 未就绪") +
            (f.hint ? " — " + f.hint : ""), true);
    } else {
      toast(result.actual === "running"
        ? `已启动 ${name}：端口 ${result.port}`
        : `${name} 状态 ${result.actual}：端口 ${result.port}`,
        result.actual !== "running");
    }
    $("new-name").value = "";
    $("new-data").value = "";
    await refresh();
    if (result.uuid) selectInstance(result.uuid);
  } catch (e) {
    toast(describeError("新建失败：", e), true);
  }
}

async function startSelected() {
  const i = current();
  if (!i) return;
  try {
    const result = await api("POST", `/api/instances/${i.uuid}/start`, {});
    if (result.actual === "failed") {
      const f = result.failure || {};
      toast("启动失败：" + (f.message || nameOf(i) + " 未就绪") +
            (f.hint ? " — " + f.hint : ""), true);
    } else {
      toast(result.actual === "running"
        ? `已启动 ${nameOf(i)}：端口 ${i.port}`
        : `${nameOf(i)} 状态 ${result.actual}`, result.actual !== "running");
    }
    await refresh();
  } catch (e) {
    toast(describeError("启动失败：", e), true);
  }
}

async function stopSelected() {
  const i = current();
  if (!i) return;
  try {
    await api("POST", `/api/instances/${i.uuid}/stop`, {});
    toast(`已停止 ${nameOf(i)}`);
    await refresh();
  } catch (e) {
    toast(describeError("停止失败：", e), true);
  }
}

async function deleteSelected() {
  const i = current();
  if (!i) return;
  const message = `删除实例 ${nameOf(i)}（uuid ${i.uuid}）？rootfs 会一并清除；` +
    `数据卷${i.data ? ` ${i.data}` : ""}会保留，` +
    `可用 us rm ${i.uuid} --purge 删除。`;
  if (!confirm(message)) return;
  try {
    await api("DELETE", `/api/instances/${i.uuid}`);
    toast(`已删除 ${nameOf(i)}`);
    await refresh();
  } catch (e) {
    toast(describeError("删除失败：", e), true);
  }
}

async function renameSelected() {
  const i = current();
  if (!i) return;
  const input = $("prop-name");
  const name = input.value.trim();
  if (!validName(name)) {
    toast("名字格式不对：1-63 位字母、数字、. _ -，首尾不能是 . 或 -", true);
    return;
  }
  try {
    await api("PATCH", `/api/instances/${i.uuid}`, { name });
    input.blur();
    toast(`已改名为 ${name}`);
    await refresh();
  } catch (e) {
    toast(describeError("改名失败：", e), true);
  }
}

document.addEventListener("click", (e) => {
  const target = e.target.closest("[data-action]");
  if (!target) return;
  const action = target.dataset.action;
  if (action === "select") selectInstance(target.dataset.uuid);
  else if (action === "tab") switchTab(target.dataset.tab);
  else if (action === "create") createInstance();
  else if (action === "start") startSelected();
  else if (action === "stop") stopSelected();
  else if (action === "delete") deleteSelected();
  else if (action === "rename") renameSelected();
  else if (action === "fs-up") loadFiles(state.file.path.split("/").slice(0, -1).join("/"));
  else if (action === "fs-refresh") loadFiles(state.file.path);
  else if (action === "fs-open") {
    if (target.dataset.kind === "dir") loadFiles(target.dataset.path);
    else previewFile(target.dataset.path);
  } else if (action === "fs-download") downloadFile(target.dataset.path);
  else if (action === "auth-connect") authConnect();
  else if (action === "auth-clear") {
    storeToken("");
    setAuthError("已清除浏览器保存的 token。");
  } else if (action === "auth-cancel") {
    // Let the user look at the (stale) page; polling stays paused while the
    // token is missing, and the header "token" button re-opens the dialog.
    authDismissed = true;
    hideAuth();
    if (!tokenValue()) $("st-daemon").textContent = "需要 token";
  } else if (action === "auth-open") {
    openAuthDialog();
  }
});

$("auth-token").value = tokenValue();
$("btn-auth").classList.toggle("authed", Boolean(tokenValue()));
$("auth-token").addEventListener("keydown", (e) => {
  if (e.key === "Enter") { e.preventDefault(); authConnect(); }
});
window.addEventListener("resize", fitTerminal);

if (tokenValue()) refresh();
else showAuth("还没有 token。粘贴一个再连接。");

setInterval(() => {
  if (!$("auth").hidden) return;
  if (!tokenValue()) return;
  refresh();
}, 3000);
