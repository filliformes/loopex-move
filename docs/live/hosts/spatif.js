'use strict';
/* Loopex Live hosted by Spatif (the PERFORMANCE tab). Loaded BEFORE the page's own script (Spatif injects it, with
 * hosts/spatif.css, at the top of <head>); it only defines window.LOOPEX_HOST, which index.html then uses for every transport.
 *   socket   same origin, ws(s)://<host>/ws (Spatif's panel socket). Out: {"t":"lx","k":key,"v":value} = set_param(key, value)
 *            on the engine. In: Spatif's own messages share the socket and are ignored, except {"t":"lx_srcs",...} (the
 *            instruments a loop can record, which instrument each loop listens to, and a short note when Spatif refuses a switch):
 *            handed to the page. {"t":"lx_lv","pk":[],"rms":[],"cur":id|null} (levels, ~30 Hz while watched) goes to callbacks.levels;
 *            out: {"t":"lx_watch"} about once a second while the page is shown (visible, non-zero size). Out: {"t":"lx_src","loop":0-15,"src":"<id>"|null} = this loop now records that instrument.
 *   feed     GET /loopex/live/live.json, /loopex/live/wNN.bin
 *   library  GET /loopex/lib?dir=<relative> -> {dirs:[..], files:[{name,size}]}
 *            POST /loopex/lib?path=<relative> (raw WAV body) -> {ok:true, path:"<relative>"}
 * Library paths are RELATIVE to Spatif's library root, with no leading slash; the page may hand us "/a/b" and we strip it. */
(function () {
  var de = document.documentElement;
  de.setAttribute('data-host', 'spatif');
  de.setAttribute('data-theme', 'dark');   /* Spatif is dark only: the page's light scheme never applies */

  var BASE = '/loopex';
  var ws = null, timer = 0, cb = null, tries = 0, lastSrcs = null, watchT = 0;
  var rel = function (p) { return String(p || '').replace(/^\/+|\/+$/g, ''); };
  var join = function (a, b) { a = rel(a); return a ? a + '/' + b : b; };

  /* Ask Spatif for the instrument levels (lx_lv, ~30 Hz) about once a second, only while this page is on screen: the tab is visible
   * and the frame has a size (a hidden PERFORMANCE tab has none). */
  function shown() { return document.visibilityState === 'visible' && de.clientWidth > 0 && de.clientHeight > 0; }
  function watch() {
    if (ws && ws.readyState === 1 && cb && cb.levels && shown()) { try { ws.send('{"t":"lx_watch"}'); } catch (e) { /* the next tick retries */ } }
  }

  function connect() {
    clearTimeout(timer);
    var sock;
    try { sock = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ws'); }
    catch (e) { timer = setTimeout(connect, 2000); return; }
    ws = sock;
    sock.onopen = function () { tries = 0; if (cb) cb.up(); watch(); };
    sock.onmessage = function (ev) {   /* Spatif's own traffic is not ours; the page reads the feed over HTTP */
      if (typeof ev.data !== 'string') return;
      var lv = ev.data.indexOf('"lx_lv"') >= 0;
      if (!lv && ev.data.indexOf('"lx_srcs"') < 0) return;
      var m; try { m = JSON.parse(ev.data); } catch (e) { return; }
      if (m && m.t === 'lx_lv') { if (cb && cb.levels) cb.levels(m); return; }
      if (!m || m.t !== 'lx_srcs') return;
      lastSrcs = m; if (cb && cb.srcs) cb.srcs(m);
    };
    sock.onerror = function () { try { sock.close(); } catch (e) { /* onclose follows */ } };
    sock.onclose = function () {
      if (ws === sock) ws = null;
      if (cb) cb.down();
      tries++;
      timer = setTimeout(connect, Math.min(1000 + tries * 500, 5000));   /* keeps trying for as long as the page is open */
    };
  }

  window.LOOPEX_HOST = {
    name: 'Spatif',
    transport: true,                       /* no Move beside it: the page shows per-loop record / play / stop / overdub / undo / clear */
    importDir: 'Loopex/Imports',
    open: function (callbacks) {
      cb = callbacks;
      if (cb.levels && !watchT) { watchT = setInterval(watch, 1000); document.addEventListener('visibilitychange', watch); }
      if (!ws) connect(); else if (ws.readyState === 1) cb.up();
      if (lastSrcs && cb.srcs) cb.srcs(lastSrcs);
    },
    sources: {   /* per-loop input instrument; levels: true = the adapter sends lx_watch and hands lx_lv to open()'s callbacks.levels */
      levels: true,
      set: function (loop, id) {
        if (!ws || ws.readyState !== 1) return false;
        ws.send(JSON.stringify({ t: 'lx_src', loop: loop | 0, src: id == null ? null : String(id) }));
        return true;
      }
    },
    send: function (key, value) {
      if (!ws || ws.readyState !== 1) return false;
      ws.send(JSON.stringify({ t: 'lx', k: String(key), v: String(value) }));
      return true;
    },
    feed: function (file) { return BASE + '/live/' + file; },
    list: function (dir) {
      return fetch(BASE + '/lib?dir=' + encodeURIComponent(rel(dir)), { cache: 'no-store', credentials: 'same-origin' }).then(function (r) {
        if (!r.ok) throw new Error('library ' + r.status);
        return r.json();
      }).then(function (d) {
        var out = [];
        (d.dirs || []).forEach(function (n) { out.push({ name: n, dir: true, path: join(dir, n) }); });
        (d.files || []).forEach(function (f) { out.push({ name: f.name, dir: false, size: f.size, path: join(dir, f.name) }); });
        return out;
      });
    },
    upload: function (dir, name, blob) {
      return fetch(BASE + '/lib?path=' + encodeURIComponent(join(dir, name)), {
        method: 'POST', body: blob, headers: { 'Content-Type': 'audio/wav' }, credentials: 'same-origin'
      }).then(function (r) {
        if (!r.ok) throw new Error('Spatif refused the upload (' + r.status + ')');
        return r.json();
      }).then(function (d) {
        if (!d || !d.ok) throw new Error('Spatif could not store the sample');
        return d.path;
      });
    }
  };
})();
