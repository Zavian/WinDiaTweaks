// ==UserScript==
// @name         YT key bug catcher (Dia Tweaks debug)
// @namespace    dia-tweaks-debug
// @version      1.1
// @updateURL    https://raw.githubusercontent.com/Zavian/WinDiaTweaks/tools/yt-keybug/tools/yt-keybug.user.js
// @downloadURL  https://raw.githubusercontent.com/Zavian/WinDiaTweaks/tools/yt-keybug/tools/yt-keybug.user.js
// @description  Records YouTube key presses, focus and pause calls. When an arrow key pauses a video, saves the record to Downloads (yt-keybug-*.txt) and shows a toast. Ctrl+Alt+Shift+Y saves one by hand.
// @match        https://www.youtube.com/*
// @run-at       document-start
// @sandbox      JavaScript
// @grant        GM_download
// @grant        unsafeWindow
// ==/UserScript==
(function () {
  'use strict';
  const W = typeof unsafeWindow !== 'undefined' ? unsafeWindow : window;
  const log = [];                       // last 300 events
  const now = () => Math.round(performance.now());
  const desc = (e) => {
    if (!e || !e.tagName) return String(e);
    const lab = e.getAttribute && (e.getAttribute('aria-label') || '');
    return e.tagName + (e.id ? '#' + e.id : '') + (e.className && typeof e.className === 'string' ? '.' + e.className.trim().split(/\s+/).slice(0, 2).join('.') : '') + (lab ? ' "' + lab.slice(0, 40) + '"' : '');
  };
  const push = (o) => { o.t = now(); o.at = new Date().toISOString(); log.push(o); if (log.length > 300) log.shift(); };
  const stack = () => (new Error().stack || '').split('\n').slice(2, 12).map(s => s.trim());

  // Keys, clicks, focus: capture phase, first to see them.
  for (const type of ['keydown', 'keyup']) {
    W.addEventListener(type, (e) => {
      push({ ev: type, key: e.key, code: e.code, trusted: e.isTrusted, repeat: e.repeat,
             mods: (e.ctrlKey ? 'C' : '') + (e.altKey ? 'A' : '') + (e.shiftKey ? 'S' : '') + (e.metaKey ? 'M' : ''),
             target: desc(e.target), active: desc(document.activeElement) });
      if (type === 'keydown' && e.key === 'Y' && e.ctrlKey && e.altKey && e.shiftKey) save('manual');
    }, true);
  }
  W.addEventListener('click', (e) => push({ ev: 'click', trusted: e.isTrusted, target: desc(e.target) }), true);
  W.addEventListener('focusin', (e) => push({ ev: 'focusin', target: desc(e.target) }), true);
  W.addEventListener('focus', () => push({ ev: 'window-focus' }));
  W.addEventListener('blur', () => push({ ev: 'window-blur' }));
  document.addEventListener('visibilitychange', () => push({ ev: 'visibility', state: document.visibilityState }));
  W.addEventListener('yt-navigate-finish', () => push({ ev: 'navigate', url: location.href }), true);

  // Who calls pause()/play().
  try {
    const P = W.HTMLMediaElement.prototype, pause = P.pause, play = P.play;
    P.pause = function () { push({ ev: 'pause()', stack: stack() }); return pause.apply(this, arguments); };
    P.play = function () { push({ ev: 'play()', stack: stack() }); return play.apply(this, arguments); };
  } catch (err) { push({ ev: 'patch-failed', err: String(err) }); }

  // Volume / mute changes on a playing video. flipped=true: it went from playing to paused inside the
  // setter with no JS pause(), i.e. Chromium's autoplay rule paused it ("Unmuting failed...").
  try {
    const proto = W.HTMLMediaElement.prototype;
    for (const prop of ['volume', 'muted']) {
      const d = Object.getOwnPropertyDescriptor(proto, prop);
      Object.defineProperty(proto, prop, {
        ...d,
        set(value) {
          const before = d.get.call(this), wasPaused = this.paused;
          d.set.call(this, value);
          if (wasPaused) return;
          const flipped = this.paused;
          if (before === d.get.call(this) && !flipped) return;
          const ua = navigator.userActivation;
          push({ ev: 'set ' + prop, from: before, to: d.get.call(this), flipped, muted: this.muted, volume: this.volume,
                 active: ua && ua.isActive, everActive: ua && ua.hasBeenActive, stack: flipped ? stack() : undefined });
        },
      });
    }
  } catch (err) { push({ ev: 'volume-patch-failed', err: String(err) }); }

  // A pause within 600 ms of an arrow key = the bug (other keys around it are kept in the record).
  let lastSave = -1e9;
  W.addEventListener('pause', (e) => {
    if (!(e.target instanceof W.HTMLVideoElement)) return;
    const ua = navigator.userActivation;
    push({ ev: 'PAUSED', target: desc(e.target), muted: e.target.muted, volume: e.target.volume,
           active: ua && ua.isActive, everActive: ua && ua.hasBeenActive });
    const recent = log.filter(o => (o.ev === 'keydown' || o.ev === 'keyup') && now() - o.t < 600);
    const arrow = recent.some(o => /^Arrow/.test(o.key));
    if (arrow && now() - lastSave > 60000) { lastSave = now(); save('arrow-paused'); }
  }, true);

  function save(reason) {
    const report = {
      reason, url: location.href, when: new Date().toISOString(), ua: navigator.userAgent,
      pageAgeMs: now(), active: desc(document.activeElement),
      extensionNodes: [...document.querySelectorAll('[src^="chrome-extension://"],[href^="chrome-extension://"]')].map(n => n.tagName + ' ' + (n.src || n.href)).slice(0, 30),
      events: log.slice(-150),
    };
    const json = JSON.stringify(report, null, 1);
    const name = 'yt-keybug-' + report.when.replace(/[:.]/g, '-') + '.txt';
    try { localStorage.setItem('ytKeybugLast', json); } catch (err) {}
    try {
      GM_download({ url: 'data:text/plain;charset=utf-8,' + encodeURIComponent(json), name, saveAs: false,
                    onerror: (er) => toast('Key log NOT saved to Downloads (' + (er && er.error) + '); it is in the console') });
    } catch (err) { console.log('[yt-keybug] download failed', err); }
    console.log('[yt-keybug] saved', reason, report);
    toast(reason === 'manual' ? 'Key log saved to Downloads' : 'Caught the arrow-key pause: saved to Downloads (' + name + ')');
  }

  function toast(text) {
    const d = document.createElement('div');
    d.textContent = text;
    d.style.cssText = 'position:fixed;z-index:2147483647;left:16px;bottom:16px;padding:10px 14px;border-radius:8px;background:#222;color:#fff;font:13px sans-serif;box-shadow:0 2px 12px #0008;pointer-events:none';
    (document.body || document.documentElement).appendChild(d);
    setTimeout(() => d.remove(), 6000);
  }
  push({ ev: 'start', url: location.href });
})();
