/* Android WebView serves the UI at http://hermit.local, which is not a secure
 * context: crypto.randomUUID is missing there and OpenUI throws on every send
 * ("crypto.randomUUID is not a function"). Define a v4 UUID before any page
 * script can call it. Desktop http://localhost already has the real one. */
(function () {
  if (typeof crypto === "undefined" || typeof crypto.randomUUID === "function")
    return;
  function uuidv4() {
    var b = new Uint8Array(16);
    if (typeof crypto.getRandomValues === "function") crypto.getRandomValues(b);
    else for (var i = 0; i < 16; i++) b[i] = Math.floor(Math.random() * 256);
    b[6] = (b[6] & 15) | 64;
    b[8] = (b[8] & 63) | 128;
    var s = "";
    for (var j = 0; j < 16; j++) s += (b[j] + 256).toString(16).slice(1);
    return s.slice(0, 8) + "-" + s.slice(8, 12) + "-" + s.slice(12, 16) +
      "-" + s.slice(16, 20) + "-" + s.slice(20);
  }
  try {
    if (typeof Crypto !== "undefined" && !Crypto.prototype.randomUUID)
      Object.defineProperty(Crypto.prototype, "randomUUID", {
        value: uuidv4, configurable: true, writable: true,
      });
  } catch (e) {}
  try {
    if (typeof crypto.randomUUID !== "function")
      Object.defineProperty(crypto, "randomUUID", {
        value: uuidv4, configurable: true, writable: true,
      });
  } catch (e) {}
})();

/* Android / in-process WebView: route /api through window.Engine instead of
 * fetch/EventSource. Classic shell already does this in api.js; UI Next used
 * raw fetch and hit MainActivity's asset interceptor (HTTP 404 / 未连接).
 *
 * Loaded before ui-next.js (classic script, not type=module). No-op when
 * window.Engine is missing (desktop --web). On Android, JavascriptInterface
 * can appear a tick after document scripts — retry briefly instead of bailing. */
(function () {
  if (typeof window === "undefined") return;
  if (window.__hermitNativeBridgeArmed) return;

  function engineReady() {
    var E = window.Engine;
    return E && typeof E.request === "function" && typeof E.poll === "function"
      ? E
      : null;
  }

  function arm(E) {
    if (window.__hermitNativeBridgeArmed) return;
    window.__hermitNativeBridgeArmed = true;

    function parseBody(text) {
      if (!text) return null;
      try {
        return JSON.parse(text);
      } catch (e) {
        return { raw: text };
      }
    }

    function nativeRequest(method, path, body) {
      var raw = E.request(method, path, body == null ? "" : String(body));
      var r = JSON.parse(raw);
      var data = parseBody(r.body);
      var status = r.status | 0;
      var ok = status >= 200 && status < 300;
      var bodyText =
        typeof r.body === "string"
          ? r.body
          : JSON.stringify(data == null ? {} : data);
      return new Response(bodyText, {
        status: status,
        statusText: ok ? "OK" : "Error",
        headers: { "content-type": r.ctype || "application/json" },
      });
    }

    function eventsStreamResponse() {
      var enc = new TextEncoder();
      var stopped = false;
      var stream = new ReadableStream({
        start: function (controller) {
          var tick = function () {
            if (stopped) return;
            var frames = "";
            try {
              frames = E.poll() || "";
            } catch (e) {
              try {
                controller.error(e);
              } catch (e2) {}
              return;
            }
            if (frames) {
              try {
                controller.enqueue(enc.encode(frames));
              } catch (e) {
                return;
              }
            }
            setTimeout(tick, frames ? 0 : 60);
          };
          tick();
        },
        cancel: function () {
          stopped = true;
        },
      });
      return new Response(stream, {
        status: 200,
        headers: {
          "content-type": "text/event-stream",
          "cache-control": "no-cache",
        },
      });
    }

    var _fetch = window.fetch.bind(window);
    window.fetch = function (input, init) {
      var url =
        typeof input === "string"
          ? input
          : input && typeof input.url === "string"
            ? input.url
            : "";
      if (!url) return _fetch(input, init);
      var u;
      try {
        u = new URL(url, location.href);
      } catch (e) {
        return _fetch(input, init);
      }
      if (!u.pathname.startsWith("/api/")) return _fetch(input, init);
      if (u.pathname === "/api/events") {
        return Promise.resolve(eventsStreamResponse());
      }
      var method = (init && init.method) || "GET";
      var body = init && init.body != null ? init.body : "";
      try {
        return Promise.resolve(
          nativeRequest(method, u.pathname + u.search, body),
        );
      } catch (e) {
        return Promise.reject(e);
      }
    };

    function NativeEventSource(url) {
      var self = this;
      this.READY_STATE = 0;
      this.readyState = 0;
      this.url = url;
      this.onopen = null;
      this.onmessage = null;
      this.onerror = null;
      this._stopped = false;
      this._tail = "";
      this._live = false;
      this._timer = null;
      this._listeners = { message: [], open: [], error: [] };

      var tick = function () {
        if (self._stopped) return;
        var frames = "";
        try {
          frames = E.poll() || "";
        } catch (e) {
          if (self._live) {
            self._live = false;
            self.readyState = 2;
            self._emit("error", e);
          }
          self._timer = setTimeout(tick, 600);
          return;
        }
        if (!self._live) {
          self._live = true;
          self.readyState = 1;
          self._emit("open", { type: "open" });
        }
        if (frames) self._feed(frames);
        self._timer = setTimeout(tick, frames ? 0 : 60);
      };
      tick();
    }
    NativeEventSource.prototype._emit = function (type, ev) {
      if (type === "open" && this.onopen) this.onopen(ev);
      if (type === "message" && this.onmessage) this.onmessage(ev);
      if (type === "error" && this.onerror) this.onerror(ev);
      var list = this._listeners[type] || [];
      for (var i = 0; i < list.length; i++) {
        try {
          list[i](ev);
        } catch (e) {}
      }
    };
    NativeEventSource.prototype._feed = function (text) {
      var parts = (this._tail + text).split("\n\n");
      this._tail = parts.pop() || "";
      for (var i = 0; i < parts.length; i++) {
        var chunk = parts[i];
        if (!chunk || !chunk.trim()) continue;
        var data = [];
        var lines = chunk.split("\n");
        for (var j = 0; j < lines.length; j++) {
          var line = lines[j];
          if (line.indexOf("data:") === 0)
            data.push(line.slice(5).replace(/^ /, ""));
        }
        if (!data.length) continue;
        var payload = data.join("\n");
        this._emit("message", {
          type: "message",
          data: payload,
          origin: location.origin,
        });
      }
    };
    NativeEventSource.prototype.close = function () {
      this._stopped = true;
      this.readyState = 2;
      if (this._timer) clearTimeout(this._timer);
    };
    NativeEventSource.prototype.addEventListener = function (type, fn) {
      if (!this._listeners[type]) this._listeners[type] = [];
      this._listeners[type].push(fn);
    };
    NativeEventSource.prototype.removeEventListener = function (type, fn) {
      var list = this._listeners[type];
      if (!list) return;
      var i = list.indexOf(fn);
      if (i >= 0) list.splice(i, 1);
    };

    var _ES = window.EventSource;
    window.EventSource = function (url, opts) {
      var u;
      try {
        u = new URL(url, location.href);
      } catch (e) {
        return new _ES(url, opts);
      }
      if (u.pathname === "/api/events") return new NativeEventSource(url);
      return new _ES(url, opts);
    };
    window.EventSource.CONNECTING = _ES.CONNECTING;
    window.EventSource.OPEN = _ES.OPEN;
    window.EventSource.CLOSED = _ES.CLOSED;

    try {
      console.info("[hermit-native-bridge] Engine bridge armed");
    } catch (e) {}
  }

  var E0 = engineReady();
  if (E0) {
    arm(E0);
    return;
  }

  // Desktop --web has no Engine: leave fetch alone after a short wait.
  var tries = 0;
  var timer = setInterval(function () {
    tries += 1;
    var E = engineReady();
    if (E) {
      clearInterval(timer);
      arm(E);
      return;
    }
    if (tries >= 50) clearInterval(timer);
  }, 20);
})();
