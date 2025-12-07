// dashboard.js — enhanced UI + websocket fallback + gauges + charts + alerts

// ---------- CONFIG ----------
const POLL_INTERVAL = 1000;
const MAX_POINTS = 60;
const QUEUE_ALERT_THRESHOLD = 30; // show warn if queue_size >= this
const ALERT_COOLDOWN_MS = 8000;   // avoid spamming alerts

// ---------- UI STATE ----------
let reqHistory = [];
let useWebsocket = true; // toggleable
let ws = null;
let lastAlertTs = 0;

// elements
const lastUpdated = document.getElementById('lastUpdated');
const rawEl = document.getElementById('raw');
const alertsEl = document.getElementById('alerts');
const togglePathsBtn = document.getElementById('togglePaths');
const pathsPanel = document.getElementById('pathsPanel');
const pathsList = document.getElementById('pathsList');
const toggleRealtime = document.getElementById('toggleRealtime');

// theme toggle
document.getElementById('themeToggle').onclick = () => {
  const body = document.body;
  body.setAttribute('data-theme', body.getAttribute('data-theme') === 'dark' ? 'light' : 'dark');
};

// realtime toggle button
toggleRealtime.onclick = () => {
  useWebsocket = !useWebsocket;
  if (!useWebsocket) { closeWS(); toggleRealtime.textContent = '🔥 Real-time (off)'; }
  else { initWS(); toggleRealtime.textContent = '🔥 Real-time'; }
};

// collapse paths
togglePathsBtn.onclick = () => {
  const open = pathsPanel.classList.toggle('open');
  if (open) pathsPanel.classList.add('open'); else pathsPanel.classList.remove('open');
};

// animate numeric change
function animateValue(el, newValue) {
  if (!el) return;
  let old = parseFloat(el.textContent.replace(/,/g,'')) || 0;
  let end = Number(newValue) || 0;
  let steps = 10, step=0;
  clearInterval(el._anim);
  el._anim = setInterval(()=>{
    step++;
    let v = old + (end-old) * (step/steps);
    el.textContent = Math.round(v).toLocaleString();
    if (step>=steps) clearInterval(el._anim);
  }, 28);
}

// ---------- POLLING vs WEBSOCKET ----------
function initWS(){
  if (ws) return;
  let proto = (location.protocol === 'https:') ? 'wss:' : 'ws:';
  let url = `${proto}//${location.host}/metrics-ws`;
  try {
    ws = new WebSocket(url);
  } catch(e) { ws = null; return; }

  ws.onopen = () => { console.info('WS connected'); toggleRealtime.style.opacity = 1; };
  ws.onmessage = (evt) => {
    try {
      const data = JSON.parse(evt.data);
      applyMetrics(data);
    } catch(e) { console.warn('ws parse', e); }
  };
  ws.onclose = () => { console.info('WS closed'); ws = null; if (useWebsocket) setTimeout(initWS, 2000); };
  ws.onerror = (e) => { console.warn('ws err', e); ws && ws.close(); ws = null; };
}

function closeWS(){
  if (ws) { ws.close(); ws = null; }
}

// fallback polling
function pollMetrics(){
  fetch('/metrics').then(r=>r.json()).then(d=>{
    applyMetrics(d);
  }).catch(e=>{
    rawEl.textContent = 'Error fetching metrics: ' + e;
  });
}

// start either websocket or polling
function startLoop(){
  if (useWebsocket) initWS();
  // always keep polling fallback running
  setInterval(()=>{ if(!ws) pollMetrics(); }, POLL_INTERVAL);
}
startLoop();

// ---------- APPLY METRICS (update UI) ----------
function applyMetrics(data){
  lastUpdated.textContent = 'Last updated: ' + new Date().toLocaleTimeString();
  animateValue(document.getElementById('uptime'), data.uptime_seconds);
  animateValue(document.getElementById('total_requests'), data.total_requests);
  animateValue(document.getElementById('active_connections'), data.active_connections);
  animateValue(document.getElementById('total_bytes_sent'), data.total_bytes_sent);
  animateValue(document.getElementById('cache_bytes'), data.cache_bytes);
  animateValue(document.getElementById('cache_entries'), data.cache_entries);
  animateValue(document.getElementById('queue_size'), data.queue_size);
  animateValue(document.getElementById('threads'), data.threads);

  rawEl.textContent = JSON.stringify(data, null, 2);

  // update throughput timeseries (total_requests)
  reqHistory.push(Number(data.total_requests) || 0);
  if (reqHistory.length > MAX_POINTS) reqHistory.shift();
  drawReqChart();

  // update health ring (based on queue + connections)
  let loadEstimate = Math.min(100, (data.active_connections * 2) + (data.queue_size * 6));
  document.getElementById('loadLabel').textContent = `${loadEstimate}%`;
  drawHealthRing(loadEstimate);

  // uptime gauge uses uptime % of a day for a visually meaningful arc
  drawUptimeGauge(data.uptime_seconds || 0);

  // per-path latency
  if (data.paths) drawPathLatency(data.paths);

  // alerts
  maybeAlert(data);

}

// ---------- ALERTS ----------
function maybeAlert(data){
  const now = Date.now();
  if (data.queue_size >= QUEUE_ALERT_THRESHOLD && (now - lastAlertTs > ALERT_COOLDOWN_MS)) {
    showAlert('Queue is high: ' + data.queue_size, 'warn');
    lastAlertTs = now;
  }
  // example: if too many connections
  if (data.active_connections > 200 && (now - lastAlertTs > ALERT_COOLDOWN_MS)) {
    showAlert('High active connections: ' + data.active_connections, 'bad');
    lastAlertTs = now;
  }
}

function showAlert(msg, level='warn'){
  const el = document.createElement('div');
  el.className = 'alert ' + (level==='bad' ? 'bad' : 'warn');
  const dot = document.createElement('div'); dot.className='dot'; dot.style.background = (level==='bad' ? 'var(--bad)' : 'var(--warn)');
  const text = document.createElement('div'); text.innerHTML = `<strong style="margin-right:8px">${level.toUpperCase()}</strong> ${msg}`;
  const close = document.createElement('button'); close.textContent='×'; close.className='icon'; close.style.marginLeft='auto';
  close.onclick = ()=>{ el.remove(); };
  el.appendChild(dot); el.appendChild(text); el.appendChild(close);
  alertsEl.prepend(el);
  // optionally auto-dismiss
  setTimeout(()=>{ el.style.opacity = '0'; setTimeout(()=>el.remove(),600); }, 9000);
}

// ---------- REQ CHART (canvas) ----------
const reqCanvas = document.getElementById('reqChart');
const rctx = reqCanvas.getContext('2d');

function drawReqChart(){
  const w = reqCanvas.width = reqCanvas.clientWidth * devicePixelRatio;
  const h = reqCanvas.height = 160 * devicePixelRatio;
  rctx.clearRect(0,0,w,h);

  if (reqHistory.length < 2) return;

  // normalize
  const max = Math.max(...reqHistory);
  const min = Math.min(...reqHistory);
  const span = Math.max(1, max - min);

  rctx.beginPath();
  rctx.lineWidth = 3 * devicePixelRatio;
  rctx.strokeStyle = 'rgba(0,208,255,0.95)';
  rctx.lineJoin = 'round';
  rctx.lineCap = 'round';

  for (let i=0; i<reqHistory.length; i++){
    const x = (i/(reqHistory.length-1)) * w;
    const y = h - ((reqHistory[i]-min)/span) * h;
    if (i===0) rctx.moveTo(x,y); else rctx.lineTo(x,y);
  }
  rctx.stroke();

  // fill gradient
  const grad = rctx.createLinearGradient(0,0,0,h);
  grad.addColorStop(0,'rgba(0,208,255,0.12)');
  grad.addColorStop(1,'rgba(0,208,255,0.01)');
  rctx.lineTo(w,h); rctx.lineTo(0,h); rctx.closePath();
  rctx.fillStyle = grad;
  rctx.fill();
}

// ---------- HEALTH RING (canvas) ----------
const healthCanvas = document.getElementById('healthRing');
const hctx = healthCanvas.getContext('2d');

function drawHealthRing(pct){
  const DPR = devicePixelRatio;
  const w = healthCanvas.width = 220 * DPR;
  const h = healthCanvas.height = 220 * DPR;
  const cx = w/2, cy = h/2, r = Math.min(w,h)/2 - 24*DPR;

  hctx.clearRect(0,0,w,h);

  // background circle
  hctx.beginPath(); hctx.arc(cx,cy,r,0,Math.PI*2);
  hctx.lineWidth = 18*DPR; hctx.strokeStyle = 'rgba(255,255,255,0.04)'; hctx.stroke();

  // arc color depending on pct
  let color = getComputedStyle(document.documentElement).getPropertyValue('--ok') || '#45ff9b';
  if (pct >= 60) color = getComputedStyle(document.documentElement).getPropertyValue('--bad') || '#ff5c5c';
  else if (pct >= 30) color = getComputedStyle(document.documentElement).getPropertyValue('--warn') || '#ffea5a';

  // arc
  const start = -Math.PI/2;
  const end = start + ((pct/100) * Math.PI * 2);

  // gradient stroke
  const grad = hctx.createLinearGradient(0,0,w,h);
  grad.addColorStop(0, color.trim());
  grad.addColorStop(1, getComputedStyle(document.documentElement).getPropertyValue('--accent').trim());

  hctx.beginPath(); hctx.arc(cx,cy,r,start,end);
  hctx.lineWidth = 18*DPR; hctx.strokeStyle = grad; hctx.lineCap = 'round'; hctx.stroke();

  // center text
  hctx.fillStyle = '#dff7ff';
  hctx.font = `${18*DPR}px Inter, Arial`; hctx.textAlign='center'; hctx.textBaseline='middle';
  hctx.fillText(`${pct}%`, cx, cy);
}

// ---------- UPTIME GAUGE ----------
const uptimeCanvas = document.getElementById('uptimeGauge');
const uctx = uptimeCanvas.getContext('2d');

function drawUptimeGauge(uptimeSeconds){
  const DPR = devicePixelRatio;
  const w = uptimeCanvas.width = 260 * DPR;
  const h = uptimeCanvas.height = 120 * DPR;
  uctx.clearRect(0,0,w,h);
  const cx = w/2, cy = h*1.05, r = Math.min(w,h)-20*DPR;

  // percent of day
  const pct = (uptimeSeconds % 86400) / 86400; // progress in current day
  const start = Math.PI; const end = start + (pct * Math.PI);

  // background arc
  uctx.beginPath(); uctx.arc(cx,cy,r/1.9, Math.PI, Math.PI*2);
  uctx.lineWidth = 14*DPR; uctx.strokeStyle = 'rgba(255,255,255,0.06)'; uctx.stroke();

  // foreground
  const grad = uctx.createLinearGradient(0,0,w,h);
  grad.addColorStop(0,'rgba(0,208,255,0.95)'); grad.addColorStop(1,'rgba(0,208,255,0.35)');
  uctx.beginPath(); uctx.arc(cx,cy,r/1.9, start, end);
  uctx.lineWidth = 14*DPR; uctx.strokeStyle = grad; uctx.lineCap='round'; uctx.stroke();

  // label
  const hours = Math.floor(uptimeSeconds / 3600);
  const mins = Math.floor((uptimeSeconds % 3600) / 60);
  uctx.fillStyle = '#dff7ff';
  uctx.font = `${12*DPR}px Inter`; uctx.textAlign='center';
  uctx.fillText(`${hours}h ${mins}m`, cx, cy - 10*DPR);
}

// ---------- PER-PATH LATENCY ----------
function drawPathLatency(pathsObj){
  // pathsObj: { "/": {count: 10, avg_ms: 1.2}, ... } (matches server JSON)
  const arr = Object.keys(pathsObj).map(k => ({ path: k, avg: pathsObj[k].avg_ms || pathsObj[k].avg || 0, cnt: pathsObj[k].count || pathsObj[k].cnt || 0 }));
  // sort desc by avg latency and show top 10
  arr.sort((a,b)=>b.avg - a.avg);
  const top = arr.slice(0, 10);

  // clear
  pathsList.innerHTML = '';
  if (top.length === 0) {
    pathsList.innerHTML = '<small class="hint">No path data</small>';
    return;
  }

  const maxAvg = Math.max(...top.map(x=>x.avg), 1);
  top.forEach(item => {
    const row = document.createElement('div');
    row.style.marginBottom = '10px';
    const label = document.createElement('div');
    label.innerHTML = `<strong style="font-size:13px">${item.path}</strong> <small class="hint">(${item.cnt})</small>`;
    label.style.display = 'flex'; label.style.justifyContent='space-between'; label.style.alignItems='center';
    const barWrap = document.createElement('div'); barWrap.className='bar';
    const barInner = document.createElement('div'); barInner.className='bar-inner';
    // compute width %
    const pct = Math.min(100, (item.avg / maxAvg) * 100);
    barInner.style.width = pct + '%';
    barWrap.appendChild(barInner);
    const meta = document.createElement('div'); meta.innerHTML = `<small class="hint">${Math.round(item.avg)} ms</small>`;
    row.appendChild(label); row.appendChild(barWrap); row.appendChild(meta);
    pathsList.appendChild(row);
  });

  // auto-open panel when data is present
  if (!pathsPanel.classList.contains('open')) {
    pathsPanel.classList.add('open');
    setTimeout(()=>{ pathsPanel.classList.remove('open'); }, 2200);
  }
}

// ---------- STARTUP: initial poll and attempt websocket ----------
(function init(){
  // initial fetch to populate UI quickly
  fetch('/metrics').then(r=>r.json()).then(d=>applyMetrics(d)).catch(e=>rawEl.textContent='Init: '+e);

  // try websocket if allowed
  if (useWebsocket) initWS();

  // also set interval to ensure we poll if WS not present
  setInterval(()=>{ if(!ws) pollMetrics(); }, POLL_INTERVAL);
})();

// helper: poll once
function pollMetrics(){ fetch('/metrics').then(r=>r.json()).then(d=>applyMetrics(d)).catch(e=>{/*console.warn*/}); }

// expose functions for debugging
window.__dashboard = { applyMetrics, drawReqChart, drawHealthRing, showAlert, initWS, closeWS };

