/* HMI panel check. Conservative ES5 on purpose: it must run on old embedded browsers.
   URL parameters: ws=<seconds> (default 1800), load=<seconds> (default 3600),
   n=<values> (default 50), hz=<rate> (default 10), auto=1 (start the tests on load),
   step=<label> (copied into every result; the summary groups by it). */
(function () {
  'use strict';
  var $ = function (id) { return document.getElementById(id); };
  var params = {};
  (location.search || '').replace(/^\?/, '').split('&').forEach(function (kv) {
    if (kv) { var p = kv.split('='); params[p[0]] = decodeURIComponent(p[1] || ''); }
  });
  var WS_SECONDS = +params.ws || 1800;
  var LOAD_SECONDS = +params.load || 3600;
  var NVALUES = +params.n || 50;
  var HZ = +params.hz || 10;
  var STEP = params.step || '';
  var PAGE_ID = Math.random().toString(36).slice(2, 8);
  var SCHEME = location.protocol.replace(':', '');
  var WSPROTO = SCHEME === 'https' ? 'wss://' : 'ws://';
  var ORIGIN = location.host;
  function now() { return new Date().getTime(); }

  /* ---- results: show, POST, queue and re-send ---- */
  var queue = [], sending = false, postFail = 0, postOk = 0, dropped = 0;
  function xhr(method, url, body, cb) {
    try {
      var x = new XMLHttpRequest();
      x.open(method, url, true);
      x.timeout = 5000;
      x.onreadystatechange = function () { if (x.readyState === 4) { cb(x.status >= 200 && x.status < 300); } };
      x.send(body);
    } catch (e) { cb(false); }
  }
  function report(kind, data) {
    var rec = { kind: kind, ts: now() / 1000, page: PAGE_ID, scheme: SCHEME, host: ORIGIN, step: STEP };
    for (var k in data) { if (data.hasOwnProperty(k)) { rec[k] = data[k]; } }
    /* Full queue: refuse new records and count them; the head may be in flight. */
    if (queue.length >= 5000) { dropped++; return; }
    if (dropped) { rec.dropped_before = dropped; }
    queue.push(JSON.stringify(rec));
    flush();
  }
  function flush() {
    if (sending || !queue.length) { return; }
    sending = true;
    var n = Math.min(queue.length, 50);
    xhr('POST', '/results', queue.slice(0, n).join('\n'), function (ok) {
      sending = false;
      if (ok) { queue.splice(0, n); postOk++; if (queue.length) { flush(); } } else { postFail++; }
    });
  }
  setInterval(flush, 5000);

  /* ---- banner and page-load counter ---- */
  var loads = 0, storage = 'n/a';
  try {
    loads = (parseInt(localStorage.getItem('hmicheck.loads'), 10) || 0) + 1;
    localStorage.setItem('hmicheck.loads', String(loads));
    storage = 'ok';
  } catch (e) { storage = 'unavailable'; }
  function banner() {
    $('banner').innerHTML = 'opened by ' + SCHEME + '://' + ORIGIN + ' | page loads: ' + loads +
      ' (storage ' + storage + ') | queued ' + queue.length + ' sent ' + postOk + ' failed ' + postFail;
  }
  setInterval(banner, 1000);

  /* ---- views ---- */
  var views = ['info', 'ws', 'touch', 'load'];
  views.forEach(function (v) {
    $('b-' + v).onclick = function () {
      views.forEach(function (w) {
        $('v-' + w).className = 'view' + (w === v ? ' on' : '');
        $('b-' + w).className = w === v ? 'on' : '';
      });
    };
  });

  /* ---- 1. engine ---- */
  function guardedEval(src) { try { return !!(new Function('return (' + src + ')'))(); } catch (e) { return false; } }
  function css(p, v) { try { return !!(window.CSS && CSS.supports && CSS.supports(p, v)); } catch (e) { return false; } }
  function yn(b) { return b ? 'yes' : 'NO'; }
  var feat = {
    userAgent: navigator.userAgent,
    devicePixelRatio: window.devicePixelRatio || 1,
    viewport: window.innerWidth + 'x' + window.innerHeight,
    screen: screen.width + 'x' + screen.height,
    asyncAwait: guardedEval('(async function () { await 1; }), true'),
    fetch: typeof window.fetch === 'function',
    WebSocket: typeof window.WebSocket !== 'undefined',
    EventSource: typeof window.EventSource !== 'undefined',
    cssSupports: !!(window.CSS && CSS.supports),
    cssGrid: css('display', 'grid'),
    cssFlex: css('display', 'flex'),
    pointerEvents: typeof window.PointerEvent !== 'undefined',
    touchEvents: 'ontouchstart' in window,
    localStorage: storage === 'ok',
    requestAnimationFrame: typeof window.requestAnimationFrame === 'function',
    performanceMemory: !!(window.performance && performance.memory)
  };
  function showInfo() {
    var s = 'UA: ' + feat.userAgent + '\nDPR ' + feat.devicePixelRatio + '  viewport ' + feat.viewport +
      '  screen ' + feat.screen +
      '\nasync/await ' + yn(feat.asyncAwait) + '  fetch ' + yn(feat.fetch) +
      '\nWebSocket ' + yn(feat.WebSocket) + '  EventSource ' + yn(feat.EventSource) +
      '\nCSS grid ' + yn(feat.cssGrid) + '  flex ' + yn(feat.cssFlex) + '  supports() ' + yn(feat.cssSupports) +
      '\npointer events ' + yn(feat.pointerEvents) + '  touch events ' + yn(feat.touchEvents) +
      '\nlocalStorage ' + yn(feat.localStorage) + '  rAF ' + yn(feat.requestAnimationFrame);
    $('info').innerHTML = '';
    $('info').appendChild(document.createTextNode(s));
  }
  showInfo();
  report('engine', feat);
  var lastViewport = feat.viewport;
  setInterval(function () {
    var v = window.innerWidth + 'x' + window.innerHeight;
    if (v !== lastViewport) { report('viewport_change', { from: lastViewport, to: v }); lastViewport = v; }
  }, 1000);

  /* ---- 2. WebSocket round trip ---- */
  function Stats() { this.a = []; this.sum = 0; }
  Stats.prototype.add = function (x) { this.a.push(x); this.sum += x; };
  Stats.prototype.summary = function () {
    if (!this.a.length) { return { n: 0 }; }
    var s = this.a.slice().sort(function (p, q) { return p - q; });
    return { n: s.length, min: s[0], avg: Math.round(this.sum / s.length * 10) / 10,
      p99: s[Math.min(s.length - 1, Math.floor(s.length * 0.99))], max: s[s.length - 1] };
  };
  var ws = { sock: null, running: false, rtt: new Stats(), sent: 0, got: 0, drops: 0, reconnects: 0,
    pending: {}, seq: 0, backoff: 500, startT: 0, timers: [] };
  function wsText() {
    var r = ws.rtt.summary();
    return (ws.running ? 'RUNNING ' : 'stopped ') + Math.round((now() - ws.startT) / 1000) + '/' + WS_SECONDS + ' s' +
      '\nRTT ms min ' + r.min + ' avg ' + r.avg + '\n p99 ' + r.p99 + ' max ' + r.max +
      '\nsent ' + ws.sent + ' echoed ' + ws.got + ' drops ' + ws.drops +
      '\nreconnects ' + ws.reconnects + '  connected ' + yn(ws.sock && ws.sock.readyState === 1);
  }
  function wsConnect() {
    if (!ws.running) { return; }
    var s;
    try { s = new WebSocket(WSPROTO + ORIGIN + '/echo'); } catch (e) { report('ws_error', { error: String(e) }); return; }
    ws.sock = s;
    s.onopen = function () { ws.backoff = 500; report('ws_open', { reconnects: ws.reconnects }); };
    s.onmessage = function (m) {
      var seq = String(m.data).split(':')[0];
      if (ws.pending[seq]) {
        ws.rtt.add(now() - ws.pending[seq]);
        delete ws.pending[seq]; ws.got++;
      }
    };
    s.onclose = function (e) {
      report('ws_close', { code: e && e.code, wasClean: e && e.wasClean });
      if (ws.running) {
        ws.reconnects++;
        var d = ws.backoff; ws.backoff = Math.min(ws.backoff * 2, 10000);
        setTimeout(wsConnect, d);
      }
    };
  }
  function wsTick() {
    var t = now(), k;
    for (k in ws.pending) {
      if (ws.pending.hasOwnProperty(k) && t - ws.pending[k] > 2000) { delete ws.pending[k]; ws.drops++; }
    }
    if (ws.sock && ws.sock.readyState === 1) {
      ws.seq++;
      ws.pending[ws.seq] = t;
      ws.sent++;
      try { ws.sock.send(ws.seq + ':' + t); } catch (e) { /* counted as drop */ }
    }
    if (t - ws.startT >= WS_SECONDS * 1000) { wsStop(); }
  }
  function wsSummary(final) {
    var r = ws.rtt.summary();
    report(final ? 'ws_final' : 'ws_summary', { rtt: r, sent: ws.sent, echoed: ws.got, drops: ws.drops,
      reconnects: ws.reconnects, target: WS_SECONDS, seconds: Math.round((now() - ws.startT) / 1000) });
  }
  function wsStart() {
    if (ws.running) { return; }
    ws.running = true; ws.startT = now(); ws.rtt = new Stats();
    ws.sent = ws.got = ws.drops = ws.reconnects = ws.seq = 0; ws.pending = {};
    wsConnect();
    ws.timers = [setInterval(wsTick, 250), setInterval(function () { wsSummary(false); }, 10000),
      setInterval(function () { $('ws-out').innerHTML = ''; $('ws-out').appendChild(document.createTextNode(wsText())); }, 500)];
  }
  function wsStop() {
    if (!ws.running) { return; }
    ws.running = false;
    for (var i = 0; i < ws.timers.length; i++) { clearInterval(ws.timers[i]); }
    try { ws.sock.close(); } catch (e) { /* ignore */ }
    wsSummary(true);
    $('ws-out').innerHTML = ''; $('ws-out').appendChild(document.createTextNode(wsText()));
  }
  $('ws-start').onclick = wsStart;
  $('ws-stop').onclick = wsStop;

  /* ---- 3. touch ---- */
  var touchLog = [];
  function tlog(s) { touchLog.push(s); if (touchLog.length > 6) { touchLog.shift(); }
    $('touch-out').innerHTML = ''; $('touch-out').appendChild(document.createTextNode(touchLog.join('\n'))); }
  var box = $('tapbox'), downT = 0, longTimer = null, lastTap = 0, longFired = false;
  function down() {
    downT = now(); longFired = false;
    clearTimeout(longTimer);
    longTimer = setTimeout(function () { longFired = true; tlog('long press'); report('touch_long_press', {}); }, 700);
  }
  function up() { clearTimeout(longTimer); }
  var usePointer = typeof window.PointerEvent !== 'undefined';
  if (usePointer) { box.addEventListener('pointerdown', down, false); box.addEventListener('pointerup', up, false); }
  else {
    box.addEventListener('touchstart', down, false); box.addEventListener('touchend', up, false);
    box.addEventListener('mousedown', down, false); box.addEventListener('mouseup', up, false);
  }
  box.addEventListener('click', function () {
    var t = now();
    if (longFired) { return; }
    var delay = t - downT;
    tlog('tap: down->click ' + delay + ' ms');
    report('touch_tap', { downToClickMs: delay });
    if (t - lastTap < 400) { tlog('double tap'); report('touch_double_tap', { gapMs: t - lastTap }); }
    lastTap = t;
  }, false);
  var sc = $('scroller'), i, rows = '';
  for (i = 1; i <= 30; i++) { rows += '<div>scroll row ' + i + '</div>'; }
  sc.innerHTML = rows;
  var scrollEvents = 0, scrollReport = null;
  sc.onscroll = function () {
    scrollEvents++;
    clearTimeout(scrollReport);
    scrollReport = setTimeout(function () {
      tlog('scroll top ' + sc.scrollTop + ' events ' + scrollEvents);
      report('touch_scroll', { scrollTop: sc.scrollTop, events: scrollEvents });
    }, 400);
  };
  var kb = $('kbd');
  kb.onfocus = function () { tlog('input focus'); report('kbd_focus', {}); };
  kb.onblur = function () { report('kbd_blur', {}); };
  if (window.visualViewport) {
    window.visualViewport.onresize = function () {
      report('visual_viewport_resize', { h: Math.round(window.visualViewport.height) });
    };
  }
  $('kb-yes').onclick = function () { tlog('keyboard: opened (manual)'); report('kbd_manual', { opened: true }); };
  $('kb-no').onclick = function () { tlog('keyboard: NOT opened (manual)'); report('kbd_manual', { opened: false }); };

  /* ---- 4. load: 50 values at 10 Hz ---- */
  var ld = { sock: null, running: false, msgs: 0, lag: new Stats(), frames: 0, fps: 0, lastSeq: 0, gaps: 0,
    startT: 0, timers: [], cells: [], pendingMsg: null, pendingAt: 0, interval: new Stats(), lastAt: 0 };
  function ldBuild() {
    var h = '', j;
    for (j = 0; j < NVALUES; j++) { h += '<span id="c' + j + '">-</span>'; }
    $('cells').innerHTML = h;
    ld.cells = [];
    for (j = 0; j < NVALUES; j++) { ld.cells.push($('c' + j)); }
  }
  function ldText() {
    var l = ld.lag.summary(), iv = ld.interval.summary();
    var mem = (window.performance && performance.memory) ? ' heap ' + Math.round(performance.memory.usedJSHeapSize / 1048576) + ' MB' : '';
    return (ld.running ? 'RUNNING ' : 'stopped ') + Math.round((now() - ld.startT) / 1000) + '/' + LOAD_SECONDS + ' s' +
      '\nfps ' + ld.fps + '  msgs ' + ld.msgs + '  gaps ' + ld.gaps +
      '\nrender lag ms avg ' + l.avg + ' p99 ' + l.p99 + ' max ' + l.max +
      '\ninterval ms avg ' + iv.avg + ' max ' + iv.max + mem;
  }
  function ldFrame() {
    if (!ld.running) { return; }
    ld.frames++;
    if (ld.pendingMsg) {
      var m = ld.pendingMsg, j;
      for (j = 0; j < ld.cells.length && j < m.v.length; j++) { ld.cells[j].firstChild.nodeValue = m.v[j]; }
      ld.lag.add(now() - ld.pendingAt);
      ld.pendingMsg = null;
    }
    window.requestAnimationFrame(ldFrame);
  }
  function ldConnect() {
    if (!ld.running) { return; }
    var s = new WebSocket(WSPROTO + ORIGIN + '/values?n=' + NVALUES + '&hz=' + HZ);
    ld.sock = s;
    s.onmessage = function (e) {
      var t = now(), m;
      try { m = JSON.parse(e.data); } catch (x) { return; }
      ld.msgs++;
      if (ld.lastSeq && m.seq !== ld.lastSeq + 1) { ld.gaps++; }
      ld.lastSeq = m.seq;
      if (ld.lastAt) { ld.interval.add(t - ld.lastAt); }
      ld.lastAt = t;
      ld.pendingMsg = m; ld.pendingAt = t;
    };
    s.onclose = function () { ld.lastSeq = 0; ld.lastAt = 0; if (ld.running) { setTimeout(ldConnect, 1000); } };
  }
  function ldSummary(final) {
    var mem = (window.performance && performance.memory) ? performance.memory.usedJSHeapSize : null;
    report(final ? 'load_final' : 'load_summary', { fps: ld.fps, msgs: ld.msgs, gaps: ld.gaps, lag: ld.lag.summary(),
      interval: ld.interval.summary(), heapBytes: mem, target: LOAD_SECONDS, seconds: Math.round((now() - ld.startT) / 1000) });
  }
  function ldStart() {
    if (ld.running) { return; }
    ldBuild();
    ld.running = true; ld.startT = now(); ld.lag = new Stats(); ld.interval = new Stats();
    ld.msgs = ld.gaps = ld.frames = 0; ld.lastSeq = 0; ld.lastAt = 0;
    ldConnect();
    if (window.requestAnimationFrame) { window.requestAnimationFrame(ldFrame); }
    var lastFrames = 0;
    ld.timers = [setInterval(function () { ld.fps = ld.frames - lastFrames; lastFrames = ld.frames;
      $('ld-out').innerHTML = ''; $('ld-out').appendChild(document.createTextNode(ldText()));
      if (now() - ld.startT >= LOAD_SECONDS * 1000) { ldStop(); } }, 1000),
      setInterval(function () { ldSummary(false); }, 10000)];
  }
  function ldStop() {
    if (!ld.running) { return; }
    ld.running = false;
    for (var j = 0; j < ld.timers.length; j++) { clearInterval(ld.timers[j]); }
    try { ld.sock.close(); } catch (e) { /* ignore */ }
    ldSummary(true);
    $('ld-out').innerHTML = ''; $('ld-out').appendChild(document.createTextNode(ldText()));
  }
  $('ld-start').onclick = ldStart;
  $('ld-stop').onclick = ldStop;

  /* ---- lifecycle ---- */
  setInterval(function () { report('heartbeat', { loads: loads }); }, 30000);
  report('page_load', { loads: loads, storage: storage, url: location.href });
  window.onerror = function (msg, src, line) { report('js_error', { msg: String(msg), line: line }); };
  document.addEventListener('visibilitychange', function () { report('visibility', { state: document.visibilityState }); }, false);
  window.addEventListener('beforeunload', function () { report('unload', {}); }, false);
  banner();
  if (params.auto === '1') { wsStart(); ldStart(); }
}());
