#include "mv/MvPixiBridge.hpp"

#include "core/Log.hpp"
#ifdef WINTER_SD_LOG
#include "core/SdLog.hpp"
#endif
#include "mv/MvCanvas2D.hpp"
#include "mv/MvInputFormBridge.hpp"
#include "mv/MvSceneExtractor.hpp"
#include "mv/MvSoftwareRenderer.hpp"
#include "vfs/MvImageDecoder.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <malloc.h>
#ifdef __SWITCH__
#include <switch.h>
#else
#include <chrono>
#include <random>
#endif

namespace winter::mv {

namespace {

// RAII top-level C++->JS stack-top guard: updates QuickJS stack top ONLY on outermost entry
// so nested JS->C->JS re-entries (e.g. document.body.appendChild -> evalScript) never overwrite it.
class JsStackTopGuard {
public:
    JsStackTopGuard(JSRuntime* rt, std::uint32_t& depth) noexcept : depth_(depth) {
        if (depth_ == 0u && rt) {
            JS_UpdateStackTop(rt);
        }
        ++depth_;
    }
    ~JsStackTopGuard() { --depth_; }

    JsStackTopGuard(const JsStackTopGuard&) = delete;
    JsStackTopGuard& operator=(const JsStackTopGuard&) = delete;

private:
    std::uint32_t& depth_;
};

// O(1) tracked QuickJS-ng allocator (both Switch devkitA64 & Linux host) using real
// `malloc_usable_size` so `js_tune_gc` never needs to walk the heap via JS_ComputeMemoryUsage.
std::size_t qjs_tracked_usable_size(const void* ptr) noexcept {
    return ptr ? ::malloc_usable_size(const_cast<void*>(ptr)) : 0u;
}
void* qjs_tracked_calloc(void* opaque, std::size_t count, std::size_t size) noexcept {
    void* p = std::calloc(count, size);
    if (p && opaque) {
        *static_cast<std::size_t*>(opaque) += ::malloc_usable_size(p);
    }
    return p;
}
void* qjs_tracked_malloc(void* opaque, std::size_t size) noexcept {
    void* p = std::malloc(size);
    if (p && opaque) {
        *static_cast<std::size_t*>(opaque) += ::malloc_usable_size(p);
    }
    return p;
}
void qjs_tracked_free(void* opaque, void* ptr) noexcept {
    if (ptr && opaque) {
        const std::size_t sz = ::malloc_usable_size(ptr);
        auto& live = *static_cast<std::size_t*>(opaque);
        live = (live >= sz) ? (live - sz) : 0u;
    }
    std::free(ptr);
}
void* qjs_tracked_realloc(void* opaque, void* ptr, std::size_t size) noexcept {
    const std::size_t old_sz = (ptr && opaque) ? ::malloc_usable_size(ptr) : 0u;
    void* p = std::realloc(ptr, size);
    if (opaque) {
        auto& live = *static_cast<std::size_t*>(opaque);
        if (p) {
            live = (live >= old_sz) ? (live - old_sz) : 0u;
            live += ::malloc_usable_size(p);
        } else if (size == 0u && ptr) {
            live = (live >= old_sz) ? (live - old_sz) : 0u;
        }
    }
    return p;
}

constexpr JSMallocFunctions kTrackedMallocFuncs{
    &qjs_tracked_calloc,
    &qjs_tracked_malloc,
    &qjs_tracked_free,
    &qjs_tracked_realloc,
    &qjs_tracked_usable_size,
};

#ifdef __SWITCH__
// Horizon OS / libnx has no `/dev/urandom`; seed QuickJS-ng via kernel ChaCha20 CSPRNG (`randomGet`).
int qjs_switch_random_bytes(void*, std::uint8_t* buf, std::size_t len) noexcept {
    if (buf && len > 0u) {
        ::randomGet(buf, len);
    }
    return 0;
}
#else
int qjs_host_random_bytes(void*, std::uint8_t* buf, std::size_t len) noexcept {
    if (!buf || len == 0u) return 0;
    std::uint64_t seed = 0x9E3779B97F4A7C15ULL ^
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    try {
        std::random_device rd;
        seed ^= (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
    } catch (...) {
        seed ^= reinterpret_cast<std::uintptr_t>(buf);
    }
    std::size_t off = 0u;
    while (off < len) {
        seed += 0x9E3779B97F4A7C15ULL;
        std::uint64_t z = seed;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z = z ^ (z >> 31);
        const std::size_t chunk = std::min<std::size_t>(sizeof(z), len - off);
        std::memcpy(buf + off, &z, chunk);
        off += chunk;
    }
    return 0;
}
#endif

#ifdef __SWITCH__
inline std::uint64_t now_monotonic_us() noexcept {
    return ::armTicksToNs(::armGetSystemTick()) / 1000ULL;
}
#else
inline std::uint64_t now_monotonic_us() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
#endif

struct SurfaceBox {
    MvPixiBridge* bridge = nullptr;
    SurfaceId id = 0u;
};

struct AudioBox {
    MvPixiBridge* bridge = nullptr;
    AudioHandle handle = 0u;
};

// 4 reachable broken skill icon links in Map026:EV11 & Map039:EV8 (`Var[77]==10/14/15/18`)
// transparently aliased (read-only, zero edit to `clean_v104`) to their verified English assets.
std::string resolve_image_url_alias(std::string_view raw_url) {
    const std::string norm = vfs::RpgmvVfs::normalize_path(raw_url);
    struct Alias {
        std::string_view prefix;
        std::string_view target;
    };
    static constexpr Alias kAliases[] = {
        {"img/pictures/skill_(\xE6\xB7\xAB\xE4\xB9\xB1)\xE8\x86\xA3\xE5\x86\x85\xE6\x94\xBE\xE5\xB0\xBF",
         "img/pictures/Skill_(Newer)OtherGeneral.png"},
        {"img/pictures/skill_(\xE5\xA5\x89\xE4\xBB\x95)\xE5\xB0\xBB\xE3\x82\xB3\xE3\x82\xAD",
         "img/pictures/Skill_(Shuffle)Leaf.png"},
        {"img/pictures/skill_(\xE5\xA5\x89\xE4\xBB\x95)\xE3\x83\x8F\xE3\x83\xBC\xE3\x83\x89\xE3\x83\x95\xE3\x82\xA7\xE3\x83\xA9",
         "img/pictures/Skill_(Shuffle)cloudAnd.png"},
        {"img/pictures/skill_(\xE5\xA4\x89\xE6\x85\x8B)\xE3\x83\x88\xE3\x82\xA4\xE3\x83\xAC\xE6\xB1\x8E\xE7\x94\xA8",
         "img/pictures/Skill_(Hound)Ranking.png"},
    };
    for (const Alias& a : kAliases) {
        if (norm.size() >= a.prefix.size() &&
            norm.compare(0u, a.prefix.size(), a.prefix) == 0 &&
            (norm.size() == a.prefix.size() || norm[a.prefix.size()] == '.')) {
            return std::string(a.target);
        }
    }
    return std::string(raw_url);
}

// Known unreachable legacy Japanese picture reference in Map059:EV1 (dead dev note map).
bool is_known_original_missing(std::string_view raw_url) noexcept {
    const std::string norm = vfs::RpgmvVfs::normalize_path(raw_url);
    static constexpr std::string_view kKnown[] = {
        "img/pictures/ev_\xE7\xB5\x90\xE8\xA1\xA3\xE3\x81\xAE\xE9\x83\xA8\xE5\xB1\x8B_ev1_0000", // ev_結衣の部屋_ev1_0000
    };
    for (std::string_view k : kKnown) {
        if (norm.size() >= k.size() && norm.compare(0u, k.size(), k) == 0) return true;
    }
    return false;
}

bool ascii_contains_ci_local(std::string_view hay, std::string_view needle) noexcept {
    if (needle.empty() || hay.size() < needle.size()) return false;
    auto low = [](char c) noexcept {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    for (std::size_t i = 0u; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0u; j < needle.size(); ++j) {
            if (low(hay[i + j]) != low(needle[j])) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

std::string js_to_std_string(JSContext* ctx, JSValueConst v) {
    if (JS_IsUndefined(v) || JS_IsNull(v)) return {};
    std::size_t len = 0u;
    const char* p = JS_ToCStringLen(ctx, &len, v);
    if (!p) return {};
    std::string out(p, len);
    JS_FreeCString(ctx, p);
    return out;
}

double js_to_f64(JSContext* ctx, JSValueConst v, double def = 0.0) noexcept {
    if (JS_IsUndefined(v) || JS_IsNull(v)) return def;
    double out = def;
    if (JS_ToFloat64(ctx, &out, v) != 0 || !std::isfinite(out)) return def;
    return out;
}

int js_to_i32(JSContext* ctx, JSValueConst v, int def = 0) noexcept {
    if (JS_IsUndefined(v) || JS_IsNull(v)) return def;
    int32_t out = def;
    if (JS_ToInt32(ctx, &out, v) != 0) return def;
    return static_cast<int>(out);
}

SurfaceId js_to_surface_id(JSContext* ctx, JSValueConst v) noexcept {
    if (JS_IsObject(v)) {
        if (auto* bridge = MvPixiBridge::from_ctx(ctx)) {
            const SurfaceId sid = bridge->surface_id_from_js(v);
            if (sid != 0u) return sid;
        }
    }
    int64_t out = 0;
    if (JS_ToInt64(ctx, &out, v) == 0 && out > 0) return static_cast<SurfaceId>(out);
    return 0u;
}

MvCanvas2D* get_canvas_arg(JSContext* ctx, int argc, JSValueConst* argv, int idx = 0) noexcept {
    if (idx >= argc) return nullptr;
    auto* bridge = MvPixiBridge::from_ctx(ctx);
    if (!bridge) return nullptr;
    return bridge->find_surface(js_to_surface_id(ctx, argv[idx]));
}

// ============================================================================
// Bootstrap JS Shims (.rodata, zero static BSS, zero stack allocation)
// ============================================================================

constexpr std::string_view kDomShimJs = R"JS(
(function(G) {
  'use strict';
  var W = G.__winter;
  G.window = G;
  G.self = G;
  G.top = G;
  G.parent = G;
  G.innerWidth = 745;
  G.innerHeight = 400;
  G.outerWidth = 745;
  G.outerHeight = 400;
  G.screenX = 0;
  G.screenY = 0;
  G.pageXOffset = 0;
  G.pageYOffset = 0;
  G.devicePixelRatio = 1;
  G.moveBy = function() {};
  G.resizeBy = function() {};
  G.focus = function() {};
  G.blur = function() {};
  G.open = function() { return null; };
  G.alert = function(m) { W.log(2, 'alert: ' + m); };
  G.prompt = function(m, d) { return d || ''; };
  G.confirm = function() { return true; };
  G.getComputedStyle = function(el) {
    return (el && el.style) ? el.style : { width: '745px', height: '400px', left: '0px', top: '0px' };
  };
  G.navigator = {
    userAgent: 'WinterMemoriesSwitch/1.0 (Nintendo Switch; Native)',
    platform: 'Switch',
    language: 'zh-CN',
    getGamepads: function() { return []; }
  };
  G.location = { href: 'index.html', search: '', pathname: '/index.html', reload: function() {} };
  G.URL = {
    createObjectURL: function() { return ''; },
    revokeObjectURL: function() {}
  };
  G.performance = { now: function() { return W.nowMs(); } };
  Date.now = function() { return W.epochMs(); };
  // Preserve YYYY/MM/DD HH:MM formatting when Date.prototype.toLocaleDateString receives options
  // (QuickJS ignores locale/options; sai_Scenefile relies on hour/minute options for save timestamps).
  (function() {
    var _origToLocaleDate = Date.prototype.toLocaleDateString;
    Date.prototype.toLocaleDateString = function(locales, options) {
      if (options && typeof options === 'object') {
        var t = this.getTime();
        if (isNaN(t)) return 'Invalid Date';
        var pad2 = function(n) { return n < 10 ? ('0' + n) : String(n); };
        var dateParts = [];
        if (options.year) dateParts.push(String(this.getFullYear()));
        if (options.month) {
          var mo = this.getMonth() + 1;
          dateParts.push(options.month === '2-digit' ? pad2(mo) : String(mo));
        }
        if (options.day) {
          var d = this.getDate();
          dateParts.push(options.day === '2-digit' ? pad2(d) : String(d));
        }
        var out = dateParts.length > 0 ? dateParts.join('/') : _origToLocaleDate.call(this);
        if (options.hour || options.minute || options.second) {
          var timeParts = [];
          if (options.hour) {
            var hr = this.getHours();
            timeParts.push(options.hour === '2-digit' ? pad2(hr) : String(hr));
          }
          if (options.minute) {
            var mi = this.getMinutes();
            timeParts.push(options.minute === '2-digit' ? pad2(mi) : String(mi));
          }
          if (options.second) {
            var sc = this.getSeconds();
            timeParts.push(options.second === '2-digit' ? pad2(sc) : String(sc));
          }
          out += ' ' + timeParts.join(':');
        }
        return out;
      }
      return _origToLocaleDate.call(this);
    };
  })();
  G.makeVideoPlayableInline = function() {};
  G.FPSMeter = function() {
    this.tickStart = function() {};
    this.tick = function() {};
    this.show = function() {};
    this.hide = function() {};
  };

  // Safe No-Op web media recording stubs (MakeScreenMovie.js)
  G.MediaStream = function() {
    this._tracks = [];
  };
  G.MediaStream.prototype.getTracks = function() { return this._tracks; };
  G.MediaStream.prototype.addTrack = function(t) { if (t) this._tracks.push(t); };
  G.MediaRecorder = function() {
    this.state = 'inactive';
  };
  G.MediaRecorder.isTypeSupported = function() { return false; };
  G.MediaRecorder.prototype.start = function() {};
  G.MediaRecorder.prototype.stop = function() {};
  G.MediaRecorder.prototype.addEventListener = function() {};
  G.Blob = function(parts, opts) {
    this.parts = parts || [];
    this.type = (opts && opts.type) || '';
    this.size = 0;
  };
  G.FileReader = function() {
    this.result = null;
    this.onload = null;
    this.onerror = null;
  };
  G.FileReader.prototype.readAsArrayBuffer = function() {
    this.result = new ArrayBuffer(0);
    if (typeof this.onload === 'function') this.onload({ target: this });
  };

  // Legacy RegExp.$1..$9 / lastMatch / input polyfill required by MV plugins (FTKR_*, YEP_*, etc.)
  (function() {
    var _reExec = RegExp.prototype.exec;
    var _reTest = RegExp.prototype.test;
    var _strMatch = String.prototype.match;
    var _strReplace = String.prototype.replace;
    for (var k = 1; k <= 9; k++) RegExp['$' + k] = '';
    RegExp.lastMatch = RegExp['$&'] = RegExp.input = RegExp['$_'] = '';
    function _setStatics(res, input) {
      if (!res) return;
      RegExp.input = RegExp['$_'] = String(input == null ? '' : input);
      RegExp.lastMatch = RegExp['$&'] = res[0] != null ? String(res[0]) : '';
      for (var i = 1; i <= 9; i++) {
        RegExp['$' + i] = (i < res.length && res[i] !== undefined) ? String(res[i]) : '';
      }
    }
    RegExp.prototype.exec = function(str) {
      var r = _reExec.call(this, str);
      _setStatics(r, str);
      return r;
    };
    RegExp.prototype.test = function(str) {
      var r = _reExec.call(this, str);
      _setStatics(r, str);
      return r !== null;
    };
    String.prototype.match = function(re) {
      if (re instanceof RegExp) {
        if (!re.global) {
          var r = _reExec.call(re, this);
          _setStatics(r, this);
          return r;
        }
        var out = [];
        re.lastIndex = 0;
        var m;
        while ((m = _reExec.call(re, this)) !== null) {
          _setStatics(m, this);
          out.push(m[0]);
          if (m[0] === '') re.lastIndex++;
        }
        return out.length ? out : null;
      }
      var rx = new RegExp(re);
      var r2 = _reExec.call(rx, this);
      _setStatics(r2, this);
      return r2;
    };
    String.prototype.replace = function(search, rep) {
      if (search instanceof RegExp) {
        var selfStr = String(this);
        if (typeof rep === 'function') {
          return _strReplace.call(selfStr, search, function() {
            var argc = arguments.length;
            var capLen = (argc >= 3 && typeof arguments[argc - 1] === 'object' && arguments[argc - 1] !== null)
              ? (argc - 3)
              : (argc >= 2 ? (argc - 2) : argc);
            _setStatics(Array.prototype.slice.call(arguments, 0, capLen), selfStr);
            return rep.apply(null, arguments);
          });
        }
        var savedLast = search.lastIndex;
        if (!search.global) {
          var m1 = _reExec.call(search, selfStr);
          _setStatics(m1, selfStr);
        } else {
          search.lastIndex = 0;
          var mg;
          while ((mg = _reExec.call(search, selfStr)) !== null) {
            _setStatics(mg, selfStr);
            if (mg[0] === '') search.lastIndex++;
          }
        }
        search.lastIndex = savedLast;
      }
      return _strReplace.call(this, search, rep);
    };
    void _reTest;
  })();

  G.console = {
    log: function() { W.log(1, Array.prototype.slice.call(arguments).join(' ')); },
    info: function() { W.log(1, Array.prototype.slice.call(arguments).join(' ')); },
    warn: function() { W.log(2, Array.prototype.slice.call(arguments).join(' ')); },
    error: function() { W.log(3, Array.prototype.slice.call(arguments).join(' ')); },
    debug: function() { W.log(0, Array.prototype.slice.call(arguments).join(' ')); }
  };

  G.setTimeout = function(fn, ms) { return W.setTimeout(fn, ms || 0); };
  G.clearTimeout = function(id) { W.clearTimer(id | 0); };
  G.setInterval = function(fn, ms) { return W.setInterval(fn, Math.max(1, ms || 16)); };
  G.clearInterval = function(id) { W.clearTimer(id | 0); };
  G.requestAnimationFrame = function(fn) { return W.raf(fn); };
  G.cancelAnimationFrame = function(id) { W.cancelRaf(id | 0); };

  // Minimal EventTarget mixin (shared functions prevent per-instance closures on canvases/images)
  function _etAddEventListener(type, fn) {
    if (!fn) return;
    var list = this._listeners[type];
    if (!list) { list = []; this._listeners[type] = list; }
    if (list.indexOf(fn) < 0) list.push(fn);
  }
  function _etRemoveEventListener(type, fn) {
    var list = this._listeners[type];
    if (!list) return;
    var i = list.indexOf(fn);
    if (i >= 0) list.splice(i, 1);
  }
  function _etDispatchEvent(type, ev) {
    var list = this._listeners[type];
    if (list) {
      var copy = list.slice();
      for (var i = 0; i < copy.length; i++) copy[i].call(this, ev);
    }
    var on = this['on' + type];
    if (typeof on === 'function') on.call(this, ev);
  }
  function EventTargetMixin(obj) {
    obj._listeners = {};
    obj.addEventListener = _etAddEventListener;
    obj.removeEventListener = _etRemoveEventListener;
    obj.dispatchEvent = _etDispatchEvent;
    return obj;
  }
  EventTargetMixin(G);

  // CanvasGradient
  function CanvasGradient(x0, y0, x1, y1) {
    this._isGrad = true;
    this.x0 = +x0 || 0; this.y0 = +y0 || 0;
    this.x1 = +x1 || 0; this.y1 = +y1 || 0;
    this.stops = [];
  }
  CanvasGradient.prototype.addColorStop = function(offset, color) {
    this.stops.push([+offset || 0, String(color)]);
  };

  // CanvasRenderingContext2D (non-owning WeakRef to canvas breaks HTMLCanvasElement <-> 2D ctx cycle)
  function CanvasRenderingContext2D(canvas) {
    this._canvasRef = (typeof WeakRef === 'function') ? new WeakRef(canvas) : null;
    this._surf = canvas._surf;
    this._globalAlpha = 1;
    this._gco = 'source-over';
    this._fillStyle = '#000000';
    this._strokeStyle = '#000000';
    this._lineWidth = 1;
    this._lineJoin = 'miter';
    this._font = '10px GameFont';
    this._textAlign = 'left';
    this._textBaseline = 'alphabetic';
    this.imageSmoothingEnabled = true;
    this._stack = [];
  }
  Object.defineProperties(CanvasRenderingContext2D.prototype, {
    canvas: {
      get: function() { return this._canvasRef ? this._canvasRef.deref() : undefined; }
    },
    globalAlpha: {
      get: function() { return this._globalAlpha; },
      set: function(v) { v = +v; if (isFinite(v)) { this._globalAlpha = v; W.canvasSetAlpha(this._surf, v); } }
    },
    globalCompositeOperation: {
      get: function() { return this._gco; },
      set: function(v) { this._gco = String(v); W.canvasSetGco(this._surf, this._gco); }
    },
    fillStyle: {
      get: function() { return this._fillStyle; },
      set: function(v) {
        this._fillStyle = v;
        if (v && v._isGrad) W.canvasSetFillGrad(this._surf, v.x0, v.y0, v.x1, v.y1, v.stops);
        else if (typeof v === 'string') W.canvasSetFillCss(this._surf, v);
      }
    },
    strokeStyle: {
      get: function() { return this._strokeStyle; },
      set: function(v) { this._strokeStyle = v; if (typeof v === 'string') W.canvasSetStrokeCss(this._surf, v); }
    },
    lineWidth: {
      get: function() { return this._lineWidth; },
      set: function(v) { v = +v; if (v > 0) { this._lineWidth = v; W.canvasSetLineWidth(this._surf, v); } }
    },
    lineJoin: {
      get: function() { return this._lineJoin; },
      set: function(v) { this._lineJoin = String(v); }
    },
    font: {
      get: function() { return this._font; },
      set: function(v) { this._font = String(v); W.canvasSetFont(this._surf, this._font); }
    },
    textAlign: {
      get: function() { return this._textAlign; },
      set: function(v) { this._textAlign = String(v); W.canvasSetAlign(this._surf, this._textAlign); }
    },
    textBaseline: {
      get: function() { return this._textBaseline; },
      set: function(v) { this._textBaseline = String(v); W.canvasSetBaseline(this._surf, this._textBaseline); }
    }
  });
  var cp = CanvasRenderingContext2D.prototype;
  cp.save = function() {
    this._stack.push([this._globalAlpha, this._gco, this._fillStyle, this._strokeStyle,
                      this._lineWidth, this._font, this._textAlign, this._textBaseline,
                      this.imageSmoothingEnabled]);
    W.canvasSave(this._surf);
  };
  cp.restore = function() {
    if (this._stack.length > 0) {
      var st = this._stack.pop();
      this._globalAlpha = st[0]; this._gco = st[1]; this._fillStyle = st[2]; this._strokeStyle = st[3];
      this._lineWidth = st[4]; this._font = st[5]; this._textAlign = st[6]; this._textBaseline = st[7];
      this.imageSmoothingEnabled = st[8];
    }
    W.canvasRestore(this._surf);
  };
  cp.setTransform = function(a, b, c, d, e, f) { W.canvasSetTransform(this._surf, +a, +b, +c, +d, +e, +f); };
  cp.createLinearGradient = function(x0, y0, x1, y1) { return new CanvasGradient(x0, y0, x1, y1); };
  cp.clearRect = function(x, y, w, h) { W.canvasClearRect(this._surf, +x, +y, +w, +h); };
  cp.fillRect = function(x, y, w, h) { W.canvasFillRect(this._surf, +x, +y, +w, +h); };
  cp.strokeRect = function(x, y, w, h) { W.canvasStrokeRect(this._surf, +x, +y, +w, +h); };
  cp.beginPath = function() { W.canvasBeginPath(this._surf); };
  cp.closePath = function() { W.canvasClosePath(this._surf); };
  cp.moveTo = function(x, y) { W.canvasMoveTo(this._surf, +x, +y); };
  cp.lineTo = function(x, y) { W.canvasLineTo(this._surf, +x, +y); };
  cp.rect = function(x, y, w, h) { W.canvasRect(this._surf, +x, +y, +w, +h); };
  cp.arc = function(cx, cy, r, sa, ea, ccw) { W.canvasArc(this._surf, +cx, +cy, +r, +sa, +ea, !!ccw); };
  cp.clip = function() { W.canvasClip(this._surf); };
  cp.fill = function() { W.canvasFill(this._surf); };
  cp.stroke = function() { W.canvasStroke(this._surf); };
  cp.drawImage = function(img) {
    if (!img || !img._surf) return;
    var iw = img.width || 0, ih = img.height || 0;
    if (iw <= 0 || ih <= 0) return;
    var sx = 0, sy = 0, sw = iw, sh = ih, dx = 0, dy = 0, dw = iw, dh = ih;
    if (arguments.length === 3) {
      dx = +arguments[1]; dy = +arguments[2];
    } else if (arguments.length === 5) {
      dx = +arguments[1]; dy = +arguments[2]; dw = +arguments[3]; dh = +arguments[4];
    } else if (arguments.length >= 9) {
      sx = +arguments[1]; sy = +arguments[2]; sw = +arguments[3]; sh = +arguments[4];
      dx = +arguments[5]; dy = +arguments[6]; dw = +arguments[7]; dh = +arguments[8];
    }
    W.canvasDrawImage(this._surf, img._surf, sx, sy, sw, sh, dx, dy, dw, dh, !!this.imageSmoothingEnabled);
  };
  cp.measureText = function(text) { return { width: W.canvasMeasureText(this._surf, String(text == null ? '' : text)) }; };
  cp.fillText = function(text, x, y, mw) { W.canvasFillText(this._surf, String(text == null ? '' : text), +x, +y, mw ? +mw : 0); };
  cp.strokeText = function(text, x, y, mw) { W.canvasStrokeText(this._surf, String(text == null ? '' : text), +x, +y, mw ? +mw : 0); };
  cp.getImageData = function(x, y, w, h) {
    w = Math.max(1, w | 0); h = Math.max(1, h | 0);
    return { width: w, height: h, data: W.canvasGetImageData(this._surf, x | 0, y | 0, w, h) };
  };
  cp.putImageData = function(im, dx, dy) {
    if (!im || !im.data) return;
    W.canvasPutImageData(this._surf, dx | 0, dy | 0, im.width | 0, im.height | 0, im.data);
  };

  // HTMLCanvasElement
  function HTMLCanvasElement(w, h) {
    this.tagName = 'CANVAS';
    this.id = '';
    this._width = Math.max(1, w | 0);
    this._height = Math.max(1, h | 0);
    this._surf = W.canvasCreate(this._width, this._height);
    this._ctx2d = null;
    this.style = { width: this._width + 'px', height: this._height + 'px' };
    EventTargetMixin(this);
  }
  Object.defineProperties(HTMLCanvasElement.prototype, {
    width: {
      get: function() { return this._width; },
      set: function(v) {
        v = Math.max(1, v | 0);
        this._width = v;
        W.canvasResize(this._surf, this._width, this._height);
      }
    },
    height: {
      get: function() { return this._height; },
      set: function(v) {
        v = Math.max(1, v | 0);
        this._height = v;
        W.canvasResize(this._surf, this._width, this._height);
      }
    }
  });
  HTMLCanvasElement.prototype.getContext = function(type) {
    if (type === '2d') {
      if (!this._ctx2d) this._ctx2d = new CanvasRenderingContext2D(this);
      return this._ctx2d;
    }
    if (type === 'webgl' || type === 'experimental-webgl') {
      return { getParameter: function() { return 4096; }, getExtension: function() { return null; } };
    }
    return null;
  };
  HTMLCanvasElement.prototype.toDataURL = function(mime, quality) {
    return W.canvasToDataURL(this._surf, mime || 'image/png', quality == null ? 0.92 : +quality);
  };
  HTMLCanvasElement.prototype.captureStream = function() {
    return new G.MediaStream();
  };
  HTMLCanvasElement.prototype.getBoundingClientRect = function() {
    return { left: 0, top: 0, width: this._width, height: this._height, right: this._width, bottom: this._height };
  };
  G.HTMLCanvasElement = HTMLCanvasElement;

  // HTMLImageElement (supports sync or Core 1 async decode via __winterAsyncImgNext)
  function HTMLImageElement() {
    this.tagName = 'IMG';
    this._surf = W.canvasCreate(1, 1);
    this._src = '';
    this.width = 0;
    this.height = 0;
    this.naturalWidth = 0;
    this.naturalHeight = 0;
    this.complete = false;
    this.style = {};
    EventTargetMixin(this);
  }
  Object.defineProperty(HTMLImageElement.prototype, 'src', {
    get: function() { return this._src; },
    set: function(url) {
      url = String(url || '');
      this._src = url;
      if (!url) {
        this.width = this.height = this.naturalWidth = this.naturalHeight = 0;
        this.complete = false;
        W.canvasResize(this._surf, 1, 1);
        return;
      }
      var self = this;
      if (G.__winterAsyncImgNext) {
        G.__winterAsyncImgNext = false;
        var ares = W.canvasLoadUrlAsync(this._surf, url, function(ok, w, h) {
          if (self._src !== url) return;
          if (ok) {
            self.width = self.naturalWidth = w;
            self.height = self.naturalHeight = h;
            self.complete = true;
            self.dispatchEvent('load', { target: self });
          } else {
            self.complete = false;
            self.dispatchEvent('error', { target: self });
          }
        });
        if (ares && ares.ready) {
          if (ares.ok) {
            self.width = self.naturalWidth = ares.width;
            self.height = self.naturalHeight = ares.height;
            self.complete = true;
            Promise.resolve().then(function() {
              if (self._src === url) self.dispatchEvent('load', { target: self });
            });
          } else {
            self.complete = false;
            Promise.resolve().then(function() {
              if (self._src === url) self.dispatchEvent('error', { target: self });
            });
          }
        } else if (!ares || !ares.ok) {
          self.complete = false;
          Promise.resolve().then(function() {
            if (self._src === url) self.dispatchEvent('error', { target: self });
          });
        }
        return;
      }
      var res = W.canvasLoadUrl(this._surf, url);
      if (res && res.ok) {
        self.width = self.naturalWidth = res.width;
        self.height = self.naturalHeight = res.height;
        self.complete = true;
        Promise.resolve().then(function() {
          if (self._src === url) self.dispatchEvent('load', { target: self });
        });
      } else {
        self.complete = false;
        Promise.resolve().then(function() {
          if (self._src === url) self.dispatchEvent('error', { target: self });
        });
      }
    }
  });
  G.Image = HTMLImageElement;
  G.HTMLImageElement = HTMLImageElement;

  // Generic lightweight DOM element stub
  function DomElement(tag) {
    this.tagName = String(tag || 'DIV').toUpperCase();
    this.id = '';
    this.className = '';
    this.innerHTML = '';
    this.textContent = '';
    this.value = '';
    this.type = '';
    this.src = '';
    this.href = '';
    this.async = false;
    this.style = { cursor: 'default', width: '0px', height: '0px', left: '0px', top: '0px' };
    this.children = [];
    this.childNodes = this.children;
    this.parentNode = null;
    this.offsetLeft = 0;
    this.offsetTop = 0;
    this.offsetWidth = 745;
    this.offsetHeight = 400;
    EventTargetMixin(this);
  }
  DomElement.prototype.appendChild = function(child) {
    if (!child) return child;
    child.parentNode = this;
    this.children.push(child);
    if (child.tagName === 'SCRIPT' && child.src) {
      var prev = G.document.currentScript;
      G.document.currentScript = child;
      var ok = W.evalScript(child.src);
      G.document.currentScript = prev;
      if (!ok) child.dispatchEvent('error', { target: child });
      else child.dispatchEvent('load', { target: child });
    }
    return child;
  };
  DomElement.prototype.removeChild = function(child) {
    var i = this.children.indexOf(child);
    if (i >= 0) this.children.splice(i, 1);
    if (child) child.parentNode = null;
    return child;
  };
  DomElement.prototype.setAttribute = function(k, v) { this[k] = v; };
  DomElement.prototype.getAttribute = function(k) { return this[k] == null ? null : this[k]; };
  DomElement.prototype.focus = function() {};
  DomElement.prototype.blur = function() {};
  DomElement.prototype.select = function() {};
  DomElement.prototype.play = function() {};
  DomElement.prototype.pause = function() {};
  DomElement.prototype.load = function() {};
  DomElement.prototype.paused = true;
  DomElement.prototype.canPlayType = function(t) { return (t && t.indexOf('ogg') >= 0) ? 'probably' : ''; };
  DomElement.prototype.getBoundingClientRect = function() {
    return { left: 0, top: 0, width: 745, height: 400, right: 745, bottom: 400 };
  };
  DomElement.prototype.getElementsByTagName = function(tag) {
    var u = String(tag || '*').toUpperCase();
    var res = [];
    for (var i = 0; i < this.children.length; i++) {
      var c = this.children[i];
      if (u === '*' || c.tagName === u) res.push(c);
    }
    return res;
  };
  G.HTMLElement = DomElement;

  var docBody = new DomElement('BODY');
  var docHead = new DomElement('HEAD');
  var doc = EventTargetMixin({
    body: docBody,
    head: docHead,
    documentElement: new DomElement('HTML'),
    title: '',
    hidden: false,
    visibilityState: 'visible',
    currentScript: null,
    activeElement: docBody,
    createElement: function(tag) {
      var t = String(tag || '').toLowerCase();
      if (t === 'canvas') return new HTMLCanvasElement(1, 1);
      if (t === 'img') return new HTMLImageElement();
      return new DomElement(t);
    },
    createTextNode: function(s) { return { nodeType: 3, textContent: String(s || '') }; },
    getElementById: function(id) {
      for (var i = 0; i < docBody.children.length; i++) {
        if (docBody.children[i].id === id) return docBody.children[i];
      }
      return null;
    },
    getElementsByTagName: function(tag) {
      var u = String(tag || '*').toUpperCase();
      if (u === 'HEAD') return [docHead];
      if (u === 'BODY') return [docBody];
      var res = [];
      for (var i = 0; i < docBody.children.length; i++) {
        if (docBody.children[i].tagName === u) res.push(docBody.children[i]);
      }
      for (var j = 0; j < docHead.children.length; j++) {
        if (docHead.children[j].tagName === u) res.push(docHead.children[j]);
      }
      return res;
    },
    querySelector: function(sel) {
      var s = String(sel || '').trim();
      if (!s) return null;
      if (s.charAt(0) === '#') return this.getElementById(s.slice(1));
      var u = s.toUpperCase();
      for (var i = 0; i < docBody.children.length; i++) {
        if (docBody.children[i].tagName === u) return docBody.children[i];
      }
      return null;
    },
    querySelectorAll: function(sel) {
      var one = this.querySelector(sel);
      return one ? [one] : [];
    },
    exitFullscreen: function() {},
    fonts: { add: function() {}, ready: Promise.resolve() }
  });
  G.document = doc;

  G.FontFace = function(name, src) {
    this.family = name;
    this.src = src;
    this.status = 'loaded';
    this.loaded = Promise.resolve(this);
  };
  G.FontFace.prototype.load = function() { return this.loaded; };

  // XMLHttpRequest backed directly by RpgmvVfs
  function XMLHttpRequest() {
    this.readyState = 0;
    this.status = 0;
    this.responseType = '';
    this.responseText = '';
    this.response = null;
    this._url = '';
    this._async = true;
    this.onload = null;
    this.onerror = null;
    EventTargetMixin(this);
  }
  XMLHttpRequest.prototype.open = function(method, url, async) {
    this._method = method;
    this._url = String(url || '');
    this._async = (async !== false);
    this.readyState = 1;
  };
  XMLHttpRequest.prototype.overrideMimeType = function() {};
  XMLHttpRequest.prototype.setRequestHeader = function() {};
  XMLHttpRequest.prototype.send = function() {
    var self = this;
    var res = (self.responseType === 'arraybuffer')
      ? W.vfsReadBinary(self._url)
      : W.vfsReadText(self._url);
    var finish = function() {
      self.readyState = 4;
      if (res && res.ok) {
        self.status = 200;
        if (self.responseType === 'arraybuffer') {
          self.response = res.buffer;
        } else {
          self.responseText = res.text;
          self.response = res.text;
        }
        self.dispatchEvent('load', { target: self });
      } else {
        self.status = 404;
        self.dispatchEvent('error', { target: self });
      }
    };
    if (self._async) Promise.resolve().then(finish);
    else finish();
  };
  G.XMLHttpRequest = XMLHttpRequest;

  // localStorage backed by IMvSaveBackend (MvSaveStore -> AtomicFile)
  G.localStorage = {
    getItem: function(k) { return W.storageGet(String(k)); },
    setItem: function(k, v) { W.storageSet(String(k), String(v)); },
    removeItem: function(k) { W.storageRemove(String(k)); },
    clear: function() {}
  };

  // Input event dispatcher called from C++ MvPixiBridge::dispatch_input
  G.__winterDispatchInput = function(kind, keyCode, button, x, y, dx, dy) {
    var ev = {
      keyCode: keyCode | 0,
      which: keyCode | 0,
      button: button | 0,
      pageX: x, pageY: y, clientX: x, clientY: y,
      deltaX: dx, deltaY: dy,
      ctrlKey: false, shiftKey: false, altKey: false, metaKey: false,
      preventDefault: function() {},
      stopPropagation: function() {}
    };
    if (kind === 0) {
      // Safe No-Op for PC-only F2..F10 keys (113..121, including MakeScreenMovie F10);
      // KeyCode 84 ('T' -> 'tasukete' anti-stuck) passes through cleanly.
      if (ev.keyCode >= 113 && ev.keyCode <= 121) return;
      doc.dispatchEvent('keydown', ev);
    } else if (kind === 1) {
      if (ev.keyCode >= 113 && ev.keyCode <= 121) return;
      doc.dispatchEvent('keyup', ev);
    } else if (kind === 2) {
      doc.dispatchEvent('mousemove', ev);
    } else if (kind === 3) {
      doc.dispatchEvent('mousedown', ev);
    } else if (kind === 4) {
      doc.dispatchEvent('mouseup', ev);
    } else if (kind === 5) {
      doc.dispatchEvent('wheel', ev);
    } else if (kind === 6 || kind === 7 || kind === 8) {
      var t = { identifier: 0, pageX: x, pageY: y, clientX: x, clientY: y };
      ev.changedTouches = [t];
      ev.touches = (kind === 8) ? [] : [t];
      doc.dispatchEvent(kind === 6 ? 'touchstart' : (kind === 7 ? 'touchmove' : 'touchend'), ev);
    }
  };
})(globalThis);
)JS";

constexpr std::string_view kPixiShimJs = R"JS(
(function(G) {
  'use strict';
  var W = G.__winter;
  var PIXI = {};
  G.PIXI = PIXI;

  PIXI.dontSayHello = function() {};
  PIXI.RENDERER_TYPE = { UNKNOWN: 0, WEBGL: 1, CANVAS: 2 };
  PIXI.SCALE_MODES = { LINEAR: 0, NEAREST: 1 };
  PIXI.GC_MODES = { AUTO: 0, MANUAL: 1 };
  PIXI.BLEND_MODES = { NORMAL: 0, ADD: 1, MULTIPLY: 2, SCREEN: 3 };
  PIXI.blendModes = PIXI.BLEND_MODES;
  PIXI.settings = { GC_MODE: 0, SCALE_MODE: 0 };
  PIXI.glCore = { VertexArrayObject: { FORCE_NATIVE: false } };

  function Point(x, y) { this.x = +x || 0; this.y = +y || 0; }
  Point.prototype.set = function(x, y) { this.x = +x || 0; this.y = (y === undefined) ? this.x : (+y || 0); return this; };
  Point.prototype.copy = function(p) { this.x = p.x; this.y = p.y; return this; };
  Point.prototype.clone = function() { return new Point(this.x, this.y); };
  Point.prototype.equals = function(p) { return p && p.x === this.x && p.y === this.y; };
  PIXI.Point = Point;
  PIXI.ObservablePoint = function(cb, scope, x, y) { this.x = +x || 0; this.y = +y || 0; };
  PIXI.ObservablePoint.prototype = Point.prototype;

  function Rectangle(x, y, w, h) {
    this.x = +x || 0; this.y = +y || 0; this.width = +w || 0; this.height = +h || 0;
  }
  Rectangle.EMPTY = new Rectangle(0, 0, 0, 0);
  Rectangle.prototype.clone = function() { return new Rectangle(this.x, this.y, this.width, this.height); };
  Rectangle.prototype.copy = function(r) {
    this.x = r.x; this.y = r.y; this.width = r.width; this.height = r.height; return this;
  };
  Rectangle.prototype.contains = function(x, y) {
    return this.width > 0 && this.height > 0 && x >= this.x && x < this.x + this.width && y >= this.y && y < this.y + this.height;
  };
  PIXI.Rectangle = Rectangle;

  function Matrix(a, b, c, d, tx, ty) {
    this.a = (a === undefined) ? 1 : a;
    this.b = b || 0;
    this.c = c || 0;
    this.d = (d === undefined) ? 1 : d;
    this.tx = tx || 0;
    this.ty = ty || 0;
  }
  Matrix.IDENTITY = new Matrix();
  Matrix.prototype.identity = function() {
    this.a = 1; this.b = 0; this.c = 0; this.d = 1; this.tx = 0; this.ty = 0; return this;
  };
  Matrix.prototype.copy = function(m) {
    this.a = m.a; this.b = m.b; this.c = m.c; this.d = m.d; this.tx = m.tx; this.ty = m.ty; return this;
  };
  Matrix.prototype.clone = function() { return new Matrix(this.a, this.b, this.c, this.d, this.tx, this.ty); };
  Matrix.prototype.apply = function(pos, out) {
    out = out || new Point();
    var x = pos.x, y = pos.y;
    out.x = this.a * x + this.c * y + this.tx;
    out.y = this.b * x + this.d * y + this.ty;
    return out;
  };
  Matrix.prototype.applyInverse = function(pos, out) {
    out = out || new Point();
    var id = 1 / (this.a * this.d + this.c * -this.b || 1);
    var x = pos.x, y = pos.y;
    out.x = this.d * id * x + -this.c * id * y + (this.ty * this.c - this.tx * this.d) * id;
    out.y = this.a * id * y + -this.b * id * x + (-this.ty * this.a + this.tx * this.b) * id;
    return out;
  };
  PIXI.Matrix = Matrix;

  function BaseTexture(source, scaleMode, resolution) {
    this.source = source || null;
    this.scaleMode = (scaleMode === undefined) ? PIXI.SCALE_MODES.LINEAR : scaleMode;
    this.resolution = resolution || 1;
    this.mipmap = false;
    this.width = (source && source.width) ? source.width : 0;
    this.height = (source && source.height) ? source.height : 0;
    this.realWidth = this.width;
    this.realHeight = this.height;
    this.hasLoaded = !!source;
    this.isLoading = false;
    this._listeners = {};
  }
  BaseTexture.prototype.update = function() {
    if (this.source) {
      this.width = this.realWidth = this.source.width || this.width;
      this.height = this.realHeight = this.source.height || this.height;
      this.hasLoaded = true;
      if (this.source._surf) W.canvasMarkDirty(this.source._surf);
    }
  };
  BaseTexture.prototype.destroy = function() { this.source = null; this.hasLoaded = false; };
  BaseTexture.prototype.on = function() {};
  BaseTexture.prototype.once = function() {};
  BaseTexture.prototype.off = function() {};
  PIXI.BaseTexture = BaseTexture;

  function Texture(baseTexture, frame, orig, trim, rotate) {
    this.baseTexture = baseTexture || new BaseTexture(null);
    this._frame = frame ? frame.clone() : new Rectangle(0, 0, this.baseTexture.width, this.baseTexture.height);
    this.orig = orig || this._frame;
    this.trim = trim || null;
    this.rotate = rotate || 0;
    this.valid = true;
    this.noFrame = !frame;
    this._updateID = 0;
  }
  Object.defineProperties(Texture.prototype, {
    frame: {
      get: function() { return this._frame; },
      set: function(r) { this._frame = r || Rectangle.EMPTY; this.noFrame = false; this._updateID++; },
      configurable: true
    },
    width: { get: function() { return this._frame.width; }, configurable: true },
    height: { get: function() { return this._frame.height; }, configurable: true }
  });
  Texture.prototype._updateUvs = function() { this._updateID++; };
  Texture.prototype.update = function() { this.baseTexture.update(); this._updateID++; };
  Texture.prototype.destroy = function(destroyBase) {
    if (destroyBase && this.baseTexture) this.baseTexture.destroy();
  };
  Texture.EMPTY = new Texture(new BaseTexture(null), new Rectangle(0, 0, 0, 0));
  Texture.fromCanvas = function(c, sm) { return new Texture(new BaseTexture(c, sm)); };
  Texture.fromImage = function(src) {
    var img = new G.Image(); img.src = src;
    return new Texture(new BaseTexture(img));
  };
  PIXI.Texture = Texture;

  PIXI.RenderTexture = {
    create: function(w, h) {
      var c = G.document.createElement('canvas');
      c.width = Math.max(1, w | 0);
      c.height = Math.max(1, h | 0);
      var t = new Texture(new BaseTexture(c), new Rectangle(0, 0, c.width, c.height));
      t._canvas = c;
      t.baseTexture._canvasRenderTarget = { canvas: c };
      return t;
    }
  };

  // Container (base of DisplayObject hierarchy — fully extensible for GraphicalDesignMode)
  function Container() {
    this._winterKind = 'Container';
    this._winterKindId = 0;
    this.position = new Point(0, 0);
    this.scale = new Point(1, 1);
    this.pivot = new Point(0, 0);
    this.skew = new Point(0, 0);
    this.rotation = 0;
    this.alpha = 1;
    this.visible = true;
    this.renderable = true;
    this.parent = null;
    this.children = [];
    this.worldAlpha = 1;
    this.worldVisible = true;
    this.localTransform = new Matrix();
    this.worldTransform = new Matrix();
    this.filters = null;
    this.filterArea = null;
    this.mask = null;
    this.interactive = false;
    this.cacheAsBitmap = false;
    this.z = 0;
  }
  Object.defineProperties(Container.prototype, {
    x: { get: function() { return this.position.x; }, set: function(v) { this.position.x = +v || 0; }, configurable: true },
    y: { get: function() { return this.position.y; }, set: function(v) { this.position.y = +v || 0; }, configurable: true },
    _filters: { get: function() { return this.filters; }, set: function(v) { this.filters = v; }, configurable: true },
    _winterKind: {
      get: function() {
        var id = this._winterKindId | 0;
        return id === 1 ? 'Sprite' : id === 2 ? 'TilingSprite' : id === 3 ? 'Graphics' : id === 4 ? 'ZLayer' : id === 5 ? 'WindowLayer' : 'Container';
      },
      set: function(v) {
        this._winterKindId =
          v === 'Sprite' ? 1 :
          v === 'TilingSprite' ? 2 :
          v === 'Graphics' ? 3 :
          v === 'ZLayer' ? 4 :
          v === 'WindowLayer' ? 5 : 0;
      },
      configurable: true
    }
  });
  Container.prototype.addChild = function(child) {
    for (var i = 0; i < arguments.length; i++) {
      var c = arguments[i];
      if (!c) continue;
      if (c.parent) c.parent.removeChild(c);
      c.parent = this;
      this.children.push(c);
    }
    return child;
  };
  Container.prototype.addChildAt = function(child, index) {
    if (!child) return child;
    if (child.parent) child.parent.removeChild(child);
    child.parent = this;
    index = Math.max(0, Math.min(index | 0, this.children.length));
    this.children.splice(index, 0, child);
    return child;
  };
  Container.prototype.removeChild = function(child) {
    for (var i = 0; i < arguments.length; i++) {
      var c = arguments[i];
      var idx = this.children.indexOf(c);
      if (idx >= 0) {
        this.children.splice(idx, 1);
        c.parent = null;
      }
    }
    return child;
  };
  Container.prototype.removeChildAt = function(index) {
    var c = this.children[index];
    if (c) { this.children.splice(index, 1); c.parent = null; }
    return c;
  };
  Container.prototype.removeChildren = function(begin, end) {
    var b = begin || 0, e = (end === undefined) ? this.children.length : end;
    var removed = this.children.splice(b, e - b);
    for (var i = 0; i < removed.length; i++) removed[i].parent = null;
    return removed;
  };
  Container.prototype.getChildIndex = function(c) { return this.children.indexOf(c); };
  Container.prototype.setChildIndex = function(c, idx) {
    var cur = this.children.indexOf(c);
    if (cur < 0) return;
    this.children.splice(cur, 1);
    this.children.splice(Math.max(0, Math.min(idx | 0, this.children.length)), 0, c);
  };
  Container.prototype.getChildAt = function(idx) { return this.children[idx]; };
  Container.prototype.swapChildren = function(a, b) {
    var i = this.children.indexOf(a), j = this.children.indexOf(b);
    if (i >= 0 && j >= 0) { this.children[i] = b; this.children[j] = a; }
  };
  Container.prototype.displayObjectUpdateTransform = function() {
    var lt = this.localTransform;
    var r = this.rotation;
    var sc = this.scale;
    var sx = sc ? sc.x : 1;
    var sy = sc ? sc.y : 1;
    var pv = this.pivot;
    var px = pv ? pv.x : 0;
    var py = pv ? pv.y : 0;
    var pos = this.position;
    var tx = pos ? pos.x : 0;
    var ty = pos ? pos.y : 0;
    var wt = this.worldTransform;
    var par = this.parent;
    if (!r && sx === 1 && sy === 1 && !px && !py) {
      lt.a = 1; lt.b = 0; lt.c = 0; lt.d = 1;
      lt.tx = tx; lt.ty = ty;
      if (par && par.worldTransform) {
        var pt = par.worldTransform;
        wt.a = pt.a; wt.b = pt.b; wt.c = pt.c; wt.d = pt.d;
        wt.tx = tx * pt.a + ty * pt.c + pt.tx;
        wt.ty = tx * pt.b + ty * pt.d + pt.ty;
        this.worldAlpha = this.alpha * par.worldAlpha;
        this.worldVisible = this.visible && par.worldVisible;
      } else {
        wt.a = 1; wt.b = 0; wt.c = 0; wt.d = 1;
        wt.tx = tx; wt.ty = ty;
        this.worldAlpha = this.alpha;
        this.worldVisible = this.visible;
      }
      return;
    }
    if (!r) {
      lt.a = sx; lt.b = 0; lt.c = 0; lt.d = sy;
      lt.tx = tx - px * sx;
      lt.ty = ty - py * sy;
    } else {
      var cr = Math.cos(r), sr = Math.sin(r);
      lt.a = cr * sx; lt.b = sr * sx;
      lt.c = -sr * sy; lt.d = cr * sy;
      lt.tx = tx - (px * lt.a + py * lt.c);
      lt.ty = ty - (px * lt.b + py * lt.d);
    }
    if (par && par.worldTransform) {
      var pt2 = par.worldTransform;
      wt.a = lt.a * pt2.a + lt.b * pt2.c;
      wt.b = lt.a * pt2.b + lt.b * pt2.d;
      wt.c = lt.c * pt2.a + lt.d * pt2.c;
      wt.d = lt.c * pt2.b + lt.d * pt2.d;
      wt.tx = lt.tx * pt2.a + lt.ty * pt2.c + pt2.tx;
      wt.ty = lt.tx * pt2.b + lt.ty * pt2.d + pt2.ty;
      this.worldAlpha = this.alpha * par.worldAlpha;
      this.worldVisible = this.visible && par.worldVisible;
    } else {
      wt.copy(lt);
      this.worldAlpha = this.alpha;
      this.worldVisible = this.visible;
    }
  };
  Container.prototype.containerUpdateTransform = function() {
    var r = this.rotation;
    var sc = this.scale;
    var sx = sc.x, sy = sc.y;
    var pv = this.pivot;
    var px = pv.x, py = pv.y;
    var pos = this.position;
    var tx = pos.x, ty = pos.y;
    var wt = this.worldTransform;
    var par = this.parent;
    if (!r && sx === 1 && sy === 1 && !px && !py) {
      if (par) {
        var pt = par.worldTransform;
        if (pt.a === 1 && pt.b === 0 && pt.c === 0 && pt.d === 1) {
          wt.a = 1; wt.b = 0; wt.c = 0; wt.d = 1;
          wt.tx = tx + pt.tx;
          wt.ty = ty + pt.ty;
        } else {
          wt.a = pt.a; wt.b = pt.b; wt.c = pt.c; wt.d = pt.d;
          wt.tx = tx * pt.a + ty * pt.c + pt.tx;
          wt.ty = tx * pt.b + ty * pt.d + pt.ty;
        }
        this.worldAlpha = this.alpha * par.worldAlpha;
        this.worldVisible = this.visible && par.worldVisible;
      } else {
        wt.a = 1; wt.b = 0; wt.c = 0; wt.d = 1;
        wt.tx = tx; wt.ty = ty;
        this.worldAlpha = this.alpha;
        this.worldVisible = this.visible;
      }
    } else {
      var la, lb, lc, ld, ltx, lty;
      if (!r) {
        la = sx; lb = 0; lc = 0; ld = sy;
        ltx = tx - px * sx;
        lty = ty - py * sy;
      } else {
        var cr, sr;
        if (this._wLastR === r) {
          cr = this._wCosR; sr = this._wSinR;
        } else {
          this._wLastR = r;
          cr = this._wCosR = Math.cos(r);
          sr = this._wSinR = Math.sin(r);
        }
        la = cr * sx; lb = sr * sx;
        lc = -sr * sy; ld = cr * sy;
        ltx = tx - (px * la + py * lc);
        lty = ty - (px * lb + py * ld);
      }
      if (par) {
        var pt2 = par.worldTransform;
        if (pt2.a === 1 && pt2.b === 0 && pt2.c === 0 && pt2.d === 1) {
          wt.a = la; wt.b = lb; wt.c = lc; wt.d = ld;
          wt.tx = ltx + pt2.tx;
          wt.ty = lty + pt2.ty;
        } else {
          wt.a = la * pt2.a + lb * pt2.c;
          wt.b = la * pt2.b + lb * pt2.d;
          wt.c = lc * pt2.a + ld * pt2.c;
          wt.d = lc * pt2.b + ld * pt2.d;
          wt.tx = ltx * pt2.a + lty * pt2.c + pt2.tx;
          wt.ty = ltx * pt2.b + lty * pt2.d + pt2.ty;
        }
        this.worldAlpha = this.alpha * par.worldAlpha;
        this.worldVisible = this.visible && par.worldVisible;
      } else {
        wt.a = la; wt.b = lb; wt.c = lc; wt.d = ld;
        wt.tx = ltx; wt.ty = lty;
        this.worldAlpha = this.alpha;
        this.worldVisible = this.visible;
      }
    }
    if (this._winterSkipChildTransformFrame && G.Graphics &&
        this._winterSkipChildTransformFrame === G.Graphics.frameCount) return;
    var chs = this._winterActiveCh || this.children;
    var n = chs.length;
    if (n === 0) return;
    for (var i = 0; i < n; i++) {
      var ch = chs[i];
      if (!ch || !ch.visible || (ch._isWindow && !(ch._openness > 0))) continue;
      if (ch.updateTransform) ch.updateTransform();
    }
  };
  Container.prototype.updateTransform = Container.prototype.containerUpdateTransform;
  Container.prototype.toGlobal = function(pos, out) {
    this.displayObjectUpdateTransform();
    return this.worldTransform.apply(pos, out);
  };
  Container.prototype.toLocal = function(pos, from, out) {
    if (from) pos = from.toGlobal(pos);
    this.displayObjectUpdateTransform();
    return this.worldTransform.applyInverse(pos, out);
  };
  Container.prototype.getLocalBounds = function(rect) {
    return (rect || new Rectangle()).copy(new Rectangle(0, 0, this._width || 0, this._height || 0));
  };
  Container.prototype.getBounds = function() {
    return new Rectangle(this.worldTransform.tx, this.worldTransform.ty, this._width || 0, this._height || 0);
  };
  Container.prototype.on = function(ev, fn) {
    if (!this._ev) this._ev = {};
    if (!this._ev[ev]) this._ev[ev] = [];
    this._ev[ev].push(fn);
    return this;
  };
  Container.prototype.once = Container.prototype.on;
  Container.prototype.off = function(ev, fn) {
    if (!this._ev || !this._ev[ev]) return this;
    var i = this._ev[ev].indexOf(fn);
    if (i >= 0) this._ev[ev].splice(i, 1);
    return this;
  };
  Container.prototype.emit = function(ev, a) {
    if (!this._ev || !this._ev[ev]) return;
    var list = this._ev[ev].slice();
    for (var i = 0; i < list.length; i++) list[i].call(this, a);
  };
  Container.prototype.renderWebGL = function() {};
  Container.prototype.renderCanvas = function() {};
  Container.prototype.destroy = function() { this.children.length = 0; this.parent = null; };
  PIXI.DisplayObject = Container;
  PIXI.Container = Container;

  // Sprite
  function Sprite(texture) {
    Container.call(this);
    this._winterKind = 'Sprite';
    this._winterKindId = 1;
    this.anchor = new Point(0, 0);
    this._texture = texture || Texture.EMPTY;
    this.tint = 0xFFFFFF;
    this.blendMode = PIXI.BLEND_MODES.NORMAL;
    this.shader = null;
    this.pluginName = 'sprite';
  }
  Sprite.prototype = Object.create(Container.prototype);
  Sprite.prototype.constructor = Sprite;
  Object.defineProperties(Sprite.prototype, {
    texture: {
      get: function() { return this._texture; },
      set: function(v) { this._texture = v || Texture.EMPTY; },
      configurable: true
    },
    width: {
      get: function() { return Math.abs(this.scale.x) * (this._texture ? this._texture.frame.width : 0); },
      set: function(v) {
        var fw = this._texture ? this._texture.frame.width : 0;
        var sign = this.scale.x < 0 ? -1 : 1;
        this.scale.x = (fw !== 0) ? (v / fw) * sign : sign;
      },
      configurable: true
    },
    height: {
      get: function() { return Math.abs(this.scale.y) * (this._texture ? this._texture.frame.height : 0); },
      set: function(v) {
        var fh = this._texture ? this._texture.frame.height : 0;
        var sign = this.scale.y < 0 ? -1 : 1;
        this.scale.y = (fh !== 0) ? (v / fh) * sign : sign;
      },
      configurable: true
    }
  });
  Sprite.prototype._renderWebGL = function() {};
  Sprite.prototype._renderCanvas = function() {};
  PIXI.Sprite = Sprite;

  // TilingSprite & PictureTilingSprite (Parallaxes, MOG_Weather_EX, BMSP_MapFog)
  function TilingSprite(texture, width, height) {
    Sprite.call(this, texture);
    this._winterKind = 'TilingSprite';
    this._winterKindId = 2;
    this._width = width || 100;
    this._height = height || 100;
    this.tileScale = new Point(1, 1);
    this.tilePosition = new Point(0, 0);
    this.uvRespectAnchor = false;
    this.clampMargin = 0.5;
  }
  TilingSprite.prototype = Object.create(Sprite.prototype);
  TilingSprite.prototype.constructor = TilingSprite;
  Object.defineProperties(TilingSprite.prototype, {
    width: { get: function() { return this._width; }, set: function(v) { this._width = +v || 0; }, configurable: true },
    height: { get: function() { return this._height; }, set: function(v) { this._height = +v || 0; }, configurable: true }
  });
  TilingSprite.prototype.updateTransform = Container.prototype.containerUpdateTransform;
  PIXI.extras = { TilingSprite: TilingSprite, PictureTilingSprite: TilingSprite };

  // Graphics (ScreenSprite + WindowLayer._windowMask)
  function GraphicsObj() {
    Container.call(this);
    this._winterKind = 'Graphics';
    this._winterKindId = 3;
    this._rects = [];
    this.graphicsData = [];
    this._fillColor = 0;
    this._fillAlpha = 1;
    this._filling = false;
    this.boundsDirty = true;
    this._currentBounds = null;
  }
  GraphicsObj.prototype = Object.create(Container.prototype);
  GraphicsObj.prototype.constructor = GraphicsObj;
  GraphicsObj.prototype.clear = function() {
    this._rects.length = 0;
    this.graphicsData.length = 0;
    this._filling = false;
    return this;
  };
  GraphicsObj.prototype.beginFill = function(color, alpha) {
    this._fillColor = color | 0;
    this._fillAlpha = (alpha === undefined) ? 1 : +alpha;
    this._filling = true;
    return this;
  };
  GraphicsObj.prototype.endFill = function() { this._filling = false; return this; };
  GraphicsObj.prototype.drawRect = function(x, y, w, h) {
    var rect = new Rectangle(+x, +y, +w, +h);
    this._rects.push({ x: +x, y: +y, w: +w, h: +h, color: this._fillColor, alpha: this._fillAlpha });
    this.graphicsData.push({ shape: rect, fillColor: this._fillColor, fillAlpha: this._fillAlpha });
    return this;
  };
  GraphicsObj.prototype.lineStyle = function() { return this; };
  GraphicsObj.prototype.moveTo = function() { return this; };
  GraphicsObj.prototype.lineTo = function() { return this; };
  PIXI.Graphics = GraphicsObj;

  // Filters (exact PIXI v4 ColorMatrixFilter + VoidFilter)
  function Filter() { this.enabled = true; this.padding = 0; this.autoFit = true; }
  PIXI.Filter = Filter;

  function VoidFilter() { Filter.call(this); this.isVoid = true; }
  VoidFilter.prototype = Object.create(Filter.prototype);
  VoidFilter.prototype.constructor = VoidFilter;

  function ColorMatrixFilter() {
    Filter.call(this);
    this.alpha = 1;
    this.reset();
  }
  ColorMatrixFilter.prototype = Object.create(Filter.prototype);
  ColorMatrixFilter.prototype.constructor = ColorMatrixFilter;
  ColorMatrixFilter.prototype.reset = function() {
    this.matrix = [1,0,0,0,0, 0,1,0,0,0, 0,0,1,0,0, 0,0,0,1,0];
  };
  ColorMatrixFilter.prototype._multiply = function(out, a, b) {
    for (var r = 0; r < 4; r++) {
      for (var c = 0; c < 5; c++) {
        var acc = (c === 4) ? a[r * 5 + 4] : 0;
        for (var k = 0; k < 4; k++) acc += a[r * 5 + k] * b[k * 5 + c];
        out[r * 5 + c] = acc;
      }
    }
    return out;
  };
  ColorMatrixFilter.prototype._loadMatrix = function(m, multiply) {
    if (multiply) {
      var out = new Array(20);
      this._multiply(out, this.matrix, m);
      this.matrix = out;
    } else {
      this.matrix = m.slice();
    }
  };
  ColorMatrixFilter.prototype.hue = function(rotation, multiply) {
    rotation = ((rotation || 0) / 180) * Math.PI;
    var cosR = Math.cos(rotation), sinR = Math.sin(rotation), sqrt = Math.sqrt;
    var w = 1 / 3, sqrW = sqrt(w);
    var a00 = cosR + (1 - cosR) * w;
    var a01 = w * (1 - cosR) - sqrW * sinR;
    var a02 = w * (1 - cosR) + sqrW * sinR;
    var a10 = w * (1 - cosR) + sqrW * sinR;
    var a11 = cosR + w * (1 - cosR);
    var a12 = w * (1 - cosR) - sqrW * sinR;
    var a20 = w * (1 - cosR) - sqrW * sinR;
    var a21 = w * (1 - cosR) + sqrW * sinR;
    var a22 = cosR + w * (1 - cosR);
    this._loadMatrix([a00,a01,a02,0,0, a10,a11,a12,0,0, a20,a21,a22,0,0, 0,0,0,1,0], multiply);
  };
  ColorMatrixFilter.prototype.saturate = function(amount, multiply) {
    var x = (amount || 0) * 2 / 3 + 1;
    var y = ((x - 1) * -0.5);
    this._loadMatrix([x,y,y,0,0, y,x,y,0,0, y,y,x,0,0, 0,0,0,1,0], multiply);
  };
  ColorMatrixFilter.prototype.greyscale = function(scale, multiply) {
    this._loadMatrix([scale,scale,scale,0,0, scale,scale,scale,0,0, scale,scale,scale,0,0, 0,0,0,1,0], multiply);
  };
  ColorMatrixFilter.prototype.brightness = function(b, multiply) {
    this._loadMatrix([b,0,0,0,0, 0,b,0,0,0, 0,0,b,0,0, 0,0,0,1,0], multiply);
  };
  PIXI.filters = { ColorMatrixFilter: ColorMatrixFilter, VoidFilter: VoidFilter };

  // pixi-tilemap stubs backed by C++ MvTilemap via ZLayer._winterTileZ
  function CompositeRectTileLayer(zIndex, bitmaps) {
    Container.call(this);
    this.zIndex = zIndex | 0;
    this.bitmaps = bitmaps || [];
    this.modificationMarker = 0;
  }
  CompositeRectTileLayer.prototype = Object.create(Container.prototype);
  CompositeRectTileLayer.prototype.constructor = CompositeRectTileLayer;
  CompositeRectTileLayer.prototype.clear = function() { this.modificationMarker++; };
  CompositeRectTileLayer.prototype.addRect = function() {};
  CompositeRectTileLayer.prototype.setBitmaps = function(b) { this.bitmaps = b || []; };
  CompositeRectTileLayer.prototype.isModified = function() { return false; };

  function ZLayer(tilemap, zIndex) {
    Container.call(this);
    this._winterKind = 'ZLayer';
    this._winterKindId = 4;
    this.tilemap = tilemap;
    this.z = zIndex | 0;
    this.zIndex = zIndex | 0;
    this._winterTileZ = zIndex | 0;
  }
  ZLayer.prototype = Object.create(Container.prototype);
  ZLayer.prototype.constructor = ZLayer;
  ZLayer.prototype.clear = function() {};
  ZLayer.prototype.cacheIfDirty = function() {};

  PIXI.tilemap = {
    TileRenderer: { DO_CLEAR: true, SCALE_MODE: PIXI.SCALE_MODES.NEAREST },
    CompositeRectTileLayer: CompositeRectTileLayer,
    ZLayer: ZLayer
  };

  // Native Renderer (WebGL mode: Graphics.isWebGL() === true)
  function NativeRenderer(width, height, options) {
    this.type = PIXI.RENDERER_TYPE.WEBGL;
    this.width = width || 745;
    this.height = height || 400;
    this.view = (options && options.view) || G.document.createElement('canvas');
    this.gl = { getParameter: function() { return 4096; } };
    this.renderingToScreen = true;
    this._activeRenderTarget = { root: true, projectionMatrix: new Matrix(), sourceFrame: new Rectangle(0, 0, this.width, this.height) };
    this._lastObjectRendered = null;
    this.plugins = {
      sprite: { render: function() {} },
      picture: { drawModes: {}, render: function() {} },
      tilemap: { render: function() {} }
    };
    this.filterManager = { pushFilter: function() {}, popFilter: function() {} };
    this.maskManager = { pushScissorMask: function() {}, popScissorMask: function() {} };
    this.currentRenderer = { start: function() {}, flush: function() {} };
    this.extract = {
      canvas: function(rt) { return (rt && rt._canvas) ? rt._canvas : G.document.createElement('canvas'); }
    };
  }
  NativeRenderer.prototype.render = function(stage, renderTexture) {
    if (!stage) return;
    this._lastObjectRendered = stage;
    if (stage.updateTransform) stage.updateTransform();
    if (renderTexture && renderTexture._canvas && renderTexture._canvas._surf) {
      W.snapStage(stage, renderTexture._canvas._surf, renderTexture.width || this.width, renderTexture.height || this.height);
    } else {
      W.recordStage(stage);
    }
  };
  NativeRenderer.prototype.resize = function(w, h) { this.width = w; this.height = h; };
  NativeRenderer.prototype.flush = function() {};
  NativeRenderer.prototype.clear = function() {};
  NativeRenderer.prototype.setObjectRenderer = function() {};
  NativeRenderer.prototype.destroy = function() {};

  PIXI.WebGLRenderer = NativeRenderer;
  PIXI.CanvasRenderer = NativeRenderer;
  PIXI.autoDetectRenderer = function(w, h, opts) { return new NativeRenderer(w, h, opts); };
})(globalThis);
)JS";

constexpr std::string_view kPluginLocalizationPatchJs = R"JS(
(function(G) {
  'use strict';
  // Lossless UI-label localization for leftover Japanese plugin labels (never alters story text
  // and never turns on empty GetInformation templates disabled by the original game).
  var alwaysPatches = {
    'sai_Scenefile': {
      'hizuke TEXT': '日期：'
    },
    'Vitsuno_PictureGallery': {
      'Command Name': '画廊'
    },
    'FTKR_SkillTreeSystem': {
      'Command Name': '学习技能',
      'Display Get Sp': '获得了 %1 点%2！'
    },
    'FTKR_CustomSimpleActorStatus': {
      'Custom 0 Display Name': '\\c[16]当前经验值',
      'Custom 2 Display Name': '\\c[16]距离下一级'
    },
    '111_InputForm': {
      'Cancel Button Text': '取消'
    },
    'CustomizeErrorScreen': {
      'メインメッセージ': '发生以下错误。'
    }
  };
  var nonEmptyOnlyPatches = {
    'GetInformation': {
      'Get Gold Text': '获得「\\I[_icon]_num\\C[14]\\G\\C[0]」！',
      'Lost Gold Text': '失去「\\I[_icon]_num\\C[14]\\G\\C[0]」……',
      'Get Item Text': '获得「\\I[_icon]_name」！\\n\\C[6]_desc1',
      'Lost Item Text': '失去「\\I[_icon]_name」……\\n\\C[6]_desc1',
      'Get Item Text Num': '获得「\\I[_icon]_name」\\C[14]_num个\\C[0]！\\n\\C[6]_desc1',
      'Lost Item Text Num': '失去「\\I[_icon]_name」\\C[14]_num个\\C[0]……\\n\\C[6]_desc1',
      'Lost Skill Text': '_actor忘记了「\\I[_icon]_name」……\\n\\C[6]_desc1',
      'Exp Up Text': '_actor获得了\\C[14]_num点\\C[0]\\C[4]_name\\C[0]！',
      'Exp Down Text': '_actor失去了\\C[14]_num点\\C[0]\\C[4]_name\\C[0]……',
      'Lv Up Text': '_actor的\\C[4]_name\\C[0]提升了\\C[14]_num级\\C[0]！',
      'Lv Down Text': '_actor的\\C[4]_name\\C[0]下降了\\C[14]_num级\\C[0]……',
      'Param Up Text': '_actor的\\C[4]_name\\C[0]提升了\\C[14]_num点\\C[0]！',
      'Param Down Text': '_actor的\\C[4]_name\\C[0]下降了\\C[14]_num点\\C[0]……',
      'Abp Up Text': '_actor获得了\\C[14]_num点\\C[0]\\C[4]_name\\C[0]！',
      'Abp Down Text': '_actor失去了\\C[14]_num点\\C[0]\\C[4]_name\\C[0]……',
      'Class Lv Up Text': '_actor的\\C[4]_class的_name\\C[0]提升了\\C[14]_num级\\C[0]！',
      'Class Lv Down Text': '_actor的\\C[4]_class的_name\\C[0]下降了\\C[14]_num级\\C[0]……',
      'Formation Lv Up Text': '\\C[4]_name的熟练度\\C[0]提升了\\C[14]_num点\\C[0]！',
      'Formation Lv Max Text': '\\C[4]_name\\C[0]已\\C[14]精通！'
    }
  };

  function applyDict(dst, name) {
    if (!dst) return;
    var ov = alwaysPatches[name];
    if (ov) {
      for (var k in ov) {
        if (Object.prototype.hasOwnProperty.call(ov, k) &&
            Object.prototype.hasOwnProperty.call(dst, k)) {
          dst[k] = ov[k];
        }
      }
    }
    var neo = nonEmptyOnlyPatches[name];
    if (neo) {
      for (var k2 in neo) {
        if (Object.prototype.hasOwnProperty.call(neo, k2) && dst[k2]) {
          dst[k2] = neo[k2];
        }
      }
    }
    // SceneGlossary stores UI labels inside a JSON-encoded GlossaryInfo string array.
    if (name === 'SceneGlossary' && typeof dst['GlossaryInfo'] === 'string' && dst['GlossaryInfo'].length > 2) {
      dst['GlossaryInfo'] = dst['GlossaryInfo']
        .replace(/用語辞典/g, '照片图鉴')
        .replace(/\\"使う\\"/g, '\\"使用\\"')
        .replace(/\\"やめる\\"/g, '\\"取消\\"');
    }
  }

  if (Array.isArray(G.$plugins)) {
    for (var i = 0; i < G.$plugins.length; i++) {
      var p = G.$plugins[i];
      if (!p || !p.parameters) continue;
      applyDict(p.parameters, p.name);
    }
  }
  if (typeof PluginManager !== 'undefined' && PluginManager._parameters) {
    for (var pname in alwaysPatches) {
      if (Object.prototype.hasOwnProperty.call(alwaysPatches, pname)) {
        applyDict(PluginManager._parameters[pname.toLowerCase()], pname);
      }
    }
    for (var pname2 in nonEmptyOnlyPatches) {
      if (Object.prototype.hasOwnProperty.call(nonEmptyOnlyPatches, pname2)) {
        applyDict(PluginManager._parameters[pname2.toLowerCase()], pname2);
      }
    }
  }
})(globalThis);
)JS";

constexpr std::string_view kMvPostHooksJs = R"JS(
(function(G) {
  'use strict';
  var W = G.__winter;

  function resolvePicturePath(name) {
    if (!name) return '';
    return (name.indexOf('/') !== -1) ? ('img/' + name + '.png') : ('img/pictures/' + name + '.png');
  }

  // Non-enumerable writable `_winterCeId` stamp on Game_Interpreter (invisible to JsonEx.stringify
  // `for..in` so `.rpgsave` stays 100% vanilla, while O(1)-readable via JS_GetProperty).
  function setWinterCeId(interp, id) {
    if (!interp) return;
    if (Object.prototype.hasOwnProperty.call(interp, '_winterCeId')) {
      interp._winterCeId = id;
    } else {
      Object.defineProperty(interp, '_winterCeId', {
        value: id, writable: true, enumerable: false, configurable: true
      });
    }
  }

  function getPccInvalidSwitchId() {
    if (typeof PluginManager !== 'undefined' && PluginManager.parameters) {
      var p = PluginManager.parameters('PictureCallCommon');
      if (p) {
        var v = parseInt(p['無効スイッチ'] || p['InvalidSwitchId'] || '0', 10);
        if (v > 0) return v;
      }
    }
    return 7;
  }

  // 1. Force pure-native Web / non-NWJS / non-mobile mode
  Utils.isNwjs = function() { return false; };
  Utils.isMobileDevice = function() { return false; };
  Utils.isMobileSafari = function() { return false; };
  Utils.isAndroidChrome = function() { return false; };
  Utils.isOptionValid = function() { return false; };

  // 2. RpgmvVfs decrypts .rpgmvp / .rpgmvo transparently -> disable JS ArrayBuffer decryptor
  Decrypter.hasEncryptedImages = false;
  Decrypter.hasEncryptedAudio = false;
  Decrypter.checkImgIgnore = function() { return true; };

  // 3. Graphics native hooks & MakeScreenMovie Safe No-Op
  Graphics.loadFont = function(name, url) { W.loadFont(String(name || ''), String(url || '')); };
  Graphics.isFontLoaded = function() { return true; };
  Graphics.pageToCanvasX = function(x) { return Math.round(+x || 0); };
  Graphics.pageToCanvasY = function(y) { return Math.round(+y || 0); };
  Graphics.isInsideCanvas = function(x, y) { return x >= 0 && x < this._width && y >= 0 && y < this._height; };
  Graphics._onKeyDown = function() {};
  Graphics._onTouchEnd = function() {};
  Graphics.printError = function(name, message) { W.log(3, 'MV Error [' + name + ']: ' + message); };
  Graphics.showFps = function() {};
  Graphics.hideFps = function() {};
  Graphics._switchFullScreen = function() {};
  Graphics._switchStretchMode = function() {};
  Graphics.showRecSign = function() {};
  Graphics.hideRecSign = function() {};
  Graphics._createRecPrinter = function() {};

  // Seed SceneManager accumulator so step_frame(1/60) ticks deterministically 1:1 with zero drift
  SceneManager._deltaTime = 1.0 / 60.0;
  SceneManager._accumulator = 1e-5;
  SceneManager.onKeyDown = function() {};
  SceneManager.isScreenRecording = function() { return false; };
  SceneManager.updateRecorder = function() {};
  SceneManager.onKeyDownForScreenMovie = function() {};
  SceneManager.catchException = function(e) {
    W.log(3, 'SceneManager exception: ' + (e && e.stack ? e.stack : String(e)));
    throw e;
  };
  // Skip expensive software snapForBackground() on Scene_Map -> Scene_Map transfers where
  // SceneManager._backgroundBitmap is never read (Menu/Save/Load still capture normally).
  // Boost menu/save snapshots ('S') at 1785 MHz with exception-safe try/finally release (Wave 11 B12).
  // Must install AFTER plugins load because sai_Scenefile.js overwrites SceneManager.snapForBackground.
  if (G.__winterPluginsLoaded && SceneManager.snapForBackground && !SceneManager._winterSnapSkipHooked) {
    var _SM_snapForBg = SceneManager.snapForBackground;
    SceneManager.snapForBackground = function() {
      if (typeof Scene_Map !== 'undefined' && this.isNextScene && this.isNextScene(Scene_Map)) {
        return;
      }
      W.boostScope(true, 'S');
      try {
        return _SM_snapForBg.apply(this, arguments);
      } finally {
        W.boostScope(false, 'S');
      }
    };
    SceneManager._winterSnapSkipHooked = true;
  }
  // Clear transient Input/TouchInput state whenever SceneManager.changeScene() commits an
  // actual scene switch so stale keys/clicks from the previous scene cannot fire on the new
  // scene's first active tick (stores zero state on $game* save objects).
  if (typeof SceneManager !== 'undefined' && SceneManager.changeScene && !SceneManager._winterChangeSceneHooked) {
    var _SM_changeScene = SceneManager.changeScene;
    SceneManager.changeScene = function() {
      var willSwitch = !!(this.isSceneChanging && this.isSceneChanging() &&
                          (!this.isCurrentSceneBusy || !this.isCurrentSceneBusy()));
      var r = _SM_changeScene.apply(this, arguments);
      if (willSwitch) {
        if (typeof Input !== 'undefined' && Input.clear) Input.clear();
        if (typeof TouchInput !== 'undefined' && TouchInput.clear) TouchInput.clear();
      }
      return r;
    };
    SceneManager._winterChangeSceneHooked = true;
  }

  // Native C++ bit-exact LZString Base64 acceleration (100% vanilla .rpgsave compatible).
  if (typeof LZString !== 'undefined' && W.lzCompressToBase64 && W.lzDecompressFromBase64 &&
      !LZString._winterNativeHooked) {
    LZString._winterOrigCompressToBase64 = LZString.compressToBase64;
    LZString._winterOrigDecompressFromBase64 = LZString.decompressFromBase64;
    LZString.compressToBase64 = function(input) {
      if (input == null) return '';
      return W.lzCompressToBase64(String(input));
    };
    LZString.decompressFromBase64 = function(input) {
      if (input == null) return '';
      if (input === '') return null;
      return W.lzDecompressFromBase64(String(input));
    };
    LZString._winterNativeHooked = true;
  }

  // 4. Bypass 6-pass CPU Sprite._executeTint & JS ShaderTilemap tile-painting (native MvTilemap handles it)
  Sprite.prototype._needsTint = function() { return false; };
  if (typeof ShaderTilemap !== 'undefined') {
    ShaderTilemap.prototype._paintAllTiles = function() {};
  }

  // 5. Tag WindowLayer for MvSceneExtractor overlap-mask layer rendering
  if (!WindowLayer.prototype._winterTagged) {
    var _WL_init = WindowLayer.prototype.initialize;
    WindowLayer.prototype.initialize = function() {
      _WL_init.apply(this, arguments);
      this._winterKind = 'WindowLayer';
      this._winterKindId = 5;
    };
    WindowLayer.prototype._winterTagged = true;
  }

  // 6. Fast O(1) native Bitmap helpers (PictureCallCommon getAlphaPixel, Window adjustTone, rotateHue, blur, snap)
  Bitmap.prototype.getAlphaPixel = function(x, y) {
    var src = (this.__canvas && this.__canvas._surf) ? this.__canvas._surf
            : (this._image && this._image._surf) ? this._image._surf : null;
    return src ? W.canvasGetAlphaPixel(src, x | 0, y | 0) : 0;
  };
  Bitmap.prototype.getPixel = function(x, y) {
    var src = (this.__canvas && this.__canvas._surf) ? this.__canvas._surf
            : (this._image && this._image._surf) ? this._image._surf : null;
    return src ? W.canvasGetPixel(src, x | 0, y | 0) : '#000000';
  };
  Bitmap.prototype.adjustTone = function(r, g, b) {
    if ((r || g || b) && this.width > 0 && this.height > 0) {
      var c = this._canvas;
      if (c && c._surf) {
        W.canvasAdjustTone(c._surf, r | 0, g | 0, b | 0);
        this._setDirty();
      }
    }
  };
  Bitmap.prototype.rotateHue = function(offset) {
    offset = ((offset % 360) + 360) % 360;
    if (offset > 0 && this.width > 0 && this.height > 0) {
      var c = this._canvas;
      if (c && c._surf) {
        W.canvasRotateHue(c._surf, offset | 0);
        this._setDirty();
      }
    }
  };
  Bitmap.prototype.blur = function() {
    if (this.width > 0 && this.height > 0) {
      var c = this._canvas;
      if (c && c._surf) {
        W.canvasBlur(c._surf);
        this._setDirty();
      }
    }
  };
  Bitmap.snap = function(stage) {
    var w = Graphics.width || 745;
    var h = Graphics.height || 400;
    var bmp = new Bitmap(w, h);
    if (stage && bmp._canvas && bmp._canvas._surf) {
      W.snapStage(stage, bmp._canvas._surf, w, h);
      stage.worldTransform.identity();
    }
    bmp._setDirty();
    return bmp;
  };

  // 7. Native WebAudio backed by IMvAudioSink (AudioManager stays 100% original JS!)
  WebAudio._initialized = true;
  WebAudio._unlocked = true;
  WebAudio.initialize = function() { this._initialized = true; return true; };
  WebAudio.createStream = function() { return null; };
  WebAudio.canPlayOgg = function() { return true; };
  WebAudio.canPlayM4a = function() { return false; };
  WebAudio.setMasterVolume = function(v) {
    this._masterVolume = +v;
    W.audioSetMasterVolume(this._masterVolume);
  };
  WebAudio.prototype.initialize = function(url) {
    this._url = String(url || '');
    this._volume = 1;
    this._pitch = 1;
    this._pan = 0;
    this._loadListeners = [];
    this._stopListeners = [];
    this._hasError = false;
    this._autoPlay = false;
    this._handle = W.audioCreate(this._url);
    var self = this;
    Promise.resolve().then(function() { self._callLoadListeners(); });
  };
  WebAudio.prototype._callLoadListeners = function() {
    while (this._loadListeners.length > 0) {
      var fn = this._loadListeners.shift();
      fn();
    }
  };
  WebAudio.prototype._onNativeStopped = function() {
    while (this._stopListeners.length > 0) {
      var fn = this._stopListeners.shift();
      fn();
    }
  };
  Object.defineProperties(WebAudio.prototype, {
    url: { get: function() { return this._url; }, configurable: true },
    volume: {
      get: function() { return this._volume; },
      set: function(v) {
        this._volume = +v;
        if (this._handle) W.audioSetParams(this._handle, this._volume, this._pitch, this._pan);
      },
      configurable: true
    },
    pitch: {
      get: function() { return this._pitch; },
      set: function(v) {
        this._pitch = +v;
        if (this._handle) W.audioSetParams(this._handle, this._volume, this._pitch, this._pan);
      },
      configurable: true
    },
    pan: {
      get: function() { return this._pan; },
      set: function(v) {
        this._pan = +v;
        if (this._handle) W.audioSetParams(this._handle, this._volume, this._pitch, this._pan);
      },
      configurable: true
    }
  });
  WebAudio.prototype.clear = function() {
    if (this._handle) { W.audioDestroy(this._handle); this._handle = null; }
    this._loadListeners = [];
    this._stopListeners = [];
  };
  WebAudio.prototype.isReady = function() { return !this._handle || W.audioIsReady(this._handle); };
  WebAudio.prototype.isError = function() { return !!this._hasError; };
  WebAudio.prototype.isPlaying = function() { return !!this._handle && W.audioIsPlaying(this._handle); };
  WebAudio.prototype.play = function(loop, offset) {
    if (!this._handle) this._handle = W.audioCreate(this._url);
    if (this._handle) W.audioPlay(this._handle, !!loop, +offset || 0, this._volume, this._pitch, this._pan, this);
  };
  WebAudio.prototype.stop = function() {
    if (this._handle) W.audioStop(this._handle);
    this._onNativeStopped();
  };
  WebAudio.prototype.fadeIn = function(dur) { if (this._handle) W.audioFadeIn(this._handle, +dur || 0); };
  WebAudio.prototype.fadeOut = function(dur) {
    var d = +dur;
    if (!(d > 0)) {
      this.stop();
      return;
    }
    if (this._handle) W.audioFadeOut(this._handle, d);
  };
  WebAudio.prototype.seek = function() { return this._handle ? W.audioSeek(this._handle) : 0; };
  WebAudio.prototype.addLoadListener = function(fn) {
    if (!fn) return;
    if (this.isReady()) fn();
    else this._loadListeners.push(fn);
  };
  WebAudio.prototype.addStopListener = function(fn) { if (fn) this._stopListeners.push(fn); };

  // Ensure AudioManager.audioFileExt always resolves to .ogg (which RpgmvVfs maps to .rpgmvo)
  AudioManager.audioFileExt = function() { return '.ogg'; };

  // Sync dynamic PictureCallCommon invalid switch id to C++ (Switch 7 in Winter Memories)
  if (G.__winterPluginsLoaded) {
    W.setPccInvalidSwitch(getPccInvalidSwitchId());
  }

  // 8. Non-invasive 111_InputForm intercept + SwitchUiSkin text hook + Nupu_AnimeSetter cache cap
  if (G.__winterPluginsLoaded && !Game_Interpreter.prototype._winterHooked) {
    var _GI_pluginCommand = Game_Interpreter.prototype.pluginCommand;
    Game_Interpreter.prototype.pluginCommand = function(command, args) {
      if (command === 'InputForm') {
        var argStr = (args && args.length) ? args.join(' ') : '';
        var curName = '';
        try {
          var m = /init_n\s*=\s*(\d+)/.exec(argStr) || /\bn\s*=\s*(\d+)/.exec(argStr);
          var aid = m ? parseInt(m[1], 10) : 1;
          if ($gameActors && $gameActors.actor(aid)) curName = $gameActors.actor(aid).name();
        } catch (_e) {}
        if (typeof Input !== 'undefined' && Input.clear) Input.clear();
        if (typeof TouchInput !== 'undefined' && TouchInput.clear) TouchInput.clear();
        var res = W.inputFormPrompt(argStr, curName);
        if (typeof Input !== 'undefined' && Input.clear) Input.clear();
        if (typeof TouchInput !== 'undefined' && TouchInput.clear) TouchInput.clear();
        if (res && res.actorId && $gameActors && $gameActors.actor(res.actorId)) {
          $gameActors.actor(res.actorId).setName(res.text);
        }
        return;
      }
      if (command === 'D_TEXT_SETTING' && args && args.length >= 2 &&
          String(args[0] || '').toUpperCase() === 'REAL_TIME' &&
          typeof $gameScreen !== 'undefined' && $gameScreen) {
        $gameScreen.dTextRealTime = (String(args[1] || '').toUpperCase() === 'ON');
        return;
      }
      if (command === 'ShowInfo' && args && args.length > 0) {
        var joined = args.join(' ');
        var transformedInfo = W.transformText(joined);
        if (transformedInfo !== joined) {
          args = transformedInfo.split(' ');
        }
      }
      if (command === 'D_TEXT' || command === 'DText' || command === 'D_TEXT_SETTING') {
        if ((command === 'D_TEXT' || command === 'DText') && args && args.length > 0) {
          var lastArg = String(args[args.length - 1] == null ? '' : args[args.length - 1]);
          var hasTrailSz = (args.length >= 2 && lastArg.trim() !== '' && !isNaN(lastArg));
          var textEnd = hasTrailSz ? (args.length - 1) : args.length;
          var rawJoined = (textEnd === 1) ? String(args[0] || '') : args.slice(0, textEnd).join(' ');
          var transformed = W.transformText(rawJoined);
          if (transformed !== rawJoined) {
            args = hasTrailSz ? [transformed, lastArg] : [transformed];
          }
          // Fast-path plain text + optional \V[n] to avoid 17-RegExp cascade every frame.
          if (hasTrailSz && /^\d+$/.test(lastArg) && typeof TranslationManager === 'undefined' &&
              typeof $gameScreen !== 'undefined' && $gameScreen &&
              typeof $gameVariables !== 'undefined' && $gameVariables) {
            var rawT = transformed;
            var hasOtherEsc = false;
            var usingVars = [];
            var resolved = rawT;
            if (rawT.indexOf('\\') >= 0) {
              resolved = rawT.replace(/\\(.)(\[\d+\])?/g, function(m, ch, br) {
                if ((ch === 'V' || ch === 'v') && br) {
                  var vid = parseInt(br.slice(1, -1), 10);
                  usingVars.push(vid);
                  var vStr = String($gameVariables.value(vid));
                  if (vStr.indexOf('\\') >= 0) {
                    hasOtherEsc = true;
                    return m;
                  }
                  return vStr;
                }
                hasOtherEsc = true;
                return m;
              });
              if (resolved.indexOf('\\') >= 0) hasOtherEsc = true;
            }
            if (!hasOtherEsc) {
              $gameScreen.dUsingVariables = ($gameScreen.dUsingVariables || []).concat(usingVars);
              $gameScreen.dTextValue = ($gameScreen.dTextValue || '') + resolved + '\n';
              $gameScreen.dTextOriginal = ($gameScreen.dTextOriginal || '') + rawT + '\n';
              $gameScreen.dTextSize = parseInt(lastArg, 10);
              return;
            }
          }
        }
        if (this.pluginCommandDTextPicture) {
          this.pluginCommandDTextPicture(command, args);
          return;
        }
      }
      if ((command === 'MWP_SETTING' || command === 'フキダシウィンドウ設定') && args && args.length >= 1) {
        var mwpSub = String(args[0] || '').toUpperCase();
        if (mwpSub === 'SKIN' || mwpSub === 'スキン') {
          var prevWaitMode = this._waitMode;
          _GI_pluginCommand.call(this, command, args);
          if (this._waitMode === 'image' && prevWaitMode !== 'image') {
            this._waitMode = prevWaitMode;
          }
          return;
        }
      }
      _GI_pluginCommand.call(this, command, args);
    };

    // Bounded ring protection for Nupu_AnimeSetter's unbounded `_NP_ImageCacheArr`
    if (typeof Game_Interpreter.prototype.SetPict === 'function') {
      var _GI_SetPict = Game_Interpreter.prototype.SetPict;
      Game_Interpreter.prototype.SetPict = function() {
        var r = _GI_SetPict.apply(this, arguments);
        if (Array.isArray(G._NP_ImageCacheArr) && G._NP_ImageCacheArr.length > 512) {
          G._NP_ImageCacheArr.splice(0, G._NP_ImageCacheArr.length - 512);
        }
        return r;
      };
    }
    Game_Interpreter.prototype._winterHooked = true;
  }

  // Transform untranslated Japanese UI terms in $dataSystem ONCE on load (zero per-frame cost,
  // zero mutation to read-only clean_v104 sample; routes through SwitchUiSkin::transform_text).
  if (typeof DataManager !== 'undefined' && DataManager.onLoad && !DataManager._winterTermsHooked) {
    var _DM_onLoad = DataManager.onLoad;
    DataManager.onLoad = function(object) {
      _DM_onLoad.call(this, object);
      if (typeof $dataSystem !== 'undefined' && object === $dataSystem && object && !object._winterTermsPatched) {
        Object.defineProperty(object, '_winterTermsPatched', {
          value: true, writable: true, enumerable: false, configurable: true
        });
        var xfArr = function(arr) {
          if (!Array.isArray(arr)) return;
          for (var i = 0; i < arr.length; i++) {
            if (typeof arr[i] === 'string' && arr[i].length > 0) {
              arr[i] = W.transformText(arr[i]);
            }
          }
        };
        if (object.terms) {
          xfArr(object.terms.basic);
          xfArr(object.terms.commands);
          if (object.terms.messages && typeof object.terms.messages === 'object') {
            for (var mk in object.terms.messages) {
              if (Object.prototype.hasOwnProperty.call(object.terms.messages, mk) &&
                  typeof object.terms.messages[mk] === 'string' &&
                  object.terms.messages[mk].length > 0) {
                object.terms.messages[mk] = W.transformText(object.terms.messages[mk]);
              }
            }
          }
        }
        xfArr(object.skillTypes);
      }
    };
    DataManager._winterTermsHooked = true;
  }

  if (G.__winterPluginsLoaded && !Game_Message.prototype._winterHooked) {
    var _gmExIdMap = new WeakMap();
    function _ensureLazyExWinForMsg(gm) {
      var exId = _gmExIdMap.get(gm);
      if (exId > 0 && typeof SceneManager !== 'undefined' && SceneManager._scene &&
          SceneManager._scene._winterEnsureExWindow) {
        SceneManager._scene._winterEnsureExWindow(exId);
      }
    }
    if (typeof Game_MessageEx !== 'undefined' && Game_MessageEx.prototype.window) {
      var _GMEx_window = Game_MessageEx.prototype.window;
      Game_MessageEx.prototype.window = function(windowId) {
        var gm = _GMEx_window.call(this, windowId);
        if (gm && windowId > 0) _gmExIdMap.set(gm, windowId | 0);
        return gm;
      };
    }
    var _GM_clear = Game_Message.prototype.clear;
    Game_Message.prototype.clear = function() {
      _GM_clear.call(this);
    };
    if (Game_Message.prototype.clearText) {
      var _GM_clearText = Game_Message.prototype.clearText;
      Game_Message.prototype.clearText = function() {
        _GM_clearText.call(this);
        _ensureLazyExWinForMsg(this);
      };
    }
    if (Game_Message.prototype.terminate) {
      var _GM_terminate = Game_Message.prototype.terminate;
      Game_Message.prototype.terminate = function() {
        var hasInput = !!((this.isChoice && this.isChoice()) ||
                          (this.isNumberInput && this.isNumberInput()) ||
                          (this.isItemChoice && this.isItemChoice()));
        if (this._permissionClose === false && !hasInput) {
          var win = this._window_MessageEx ||
                    (this.windowMessageEx ? this.windowMessageEx() : null);
          if (!win && typeof SceneManager !== 'undefined' && SceneManager._scene) {
            var exId = _gmExIdMap.get(this);
            if (exId > 0 && SceneManager._scene._messageExWindows) {
              win = SceneManager._scene._messageExWindows[exId];
            } else if (typeof $gameMessage !== 'undefined' && this === $gameMessage) {
              win = SceneManager._scene._messageWindow ||
                    (SceneManager._scene._messageExWindows
                       ? SceneManager._scene._messageExWindows[0] : null);
            }
          }
          if (win && (win._openness > 0 || win.openness > 0 || win._opening)) {
            win._winterAmbientBubble = true;
          }
        }
        if (this.permitClose) this.permitClose();
        return _GM_terminate.call(this);
      };
    }
    var _GM_add = Game_Message.prototype.add;
    Game_Message.prototype.add = function(text) {
      if (typeof text === 'string') {
        text = W.transformText(text);
      }
      _ensureLazyExWinForMsg(this);
      _GM_add.call(this, text);
    };
    if (Game_Message.prototype.setChoices) {
      var _GM_setChoices = Game_Message.prototype.setChoices;
      Game_Message.prototype.setChoices = function() {
        _ensureLazyExWinForMsg(this);
        return _GM_setChoices.apply(this, arguments);
      };
    }
    if (Game_Message.prototype.setNumberInput) {
      var _GM_setNumInput = Game_Message.prototype.setNumberInput;
      Game_Message.prototype.setNumberInput = function() {
        _ensureLazyExWinForMsg(this);
        return _GM_setNumInput.apply(this, arguments);
      };
    }
    if (Game_Message.prototype.setItemChoice) {
      var _GM_setItemChoice = Game_Message.prototype.setItemChoice;
      Game_Message.prototype.setItemChoice = function() {
        _ensureLazyExWinForMsg(this);
        return _GM_setItemChoice.apply(this, arguments);
      };
    }
    if (typeof Window_Message !== 'undefined') {
      var _winterTagMsgAmbient = function(win) {
        var gm = win._gameMessage || (typeof $gameMessage !== 'undefined' ? $gameMessage : null);
        var prohibitClose = !!(gm && gm._permissionClose === false);
        var hasInput = !!(gm && ((gm.isChoice && gm.isChoice()) ||
                                 (gm.isNumberInput && gm.isNumberInput()) ||
                                 (gm.isItemChoice && gm.isItemChoice())));
        var mapRunning = !!(typeof $gameMap !== 'undefined' && $gameMap &&
                            $gameMap.isEventRunning && $gameMap.isEventRunning() &&
                            !(G.__winterMapInterpFromHover &&
                              !($gameMap.isAnyEventStarting && $gameMap.isAnyEventStarting())));
        win._winterAmbientBubble = (!mapRunning && !hasInput && prohibitClose);
      };
      var _WM_startMessage = Window_Message.prototype.startMessage;
      Window_Message.prototype.startMessage = function() {
        _winterTagMsgAmbient(this);
        return _WM_startMessage.apply(this, arguments);
      };
      if (typeof Window_MessageEx !== 'undefined' && Window_MessageEx.prototype.startMessage) {
        var _WMEx_startMessage = Window_MessageEx.prototype.startMessage;
        Window_MessageEx.prototype.startMessage = function() {
          _winterTagMsgAmbient(this);
          return _WMEx_startMessage.apply(this, arguments);
        };
      }
      var _WM_update = Window_Message.prototype.update;
      Window_Message.prototype.update = function() {
        var r = _WM_update.apply(this, arguments);
        if (this._winterAmbientBubble && this._openness <= 0 && !this._opening) {
          this._winterAmbientBubble = false;
        }
        return r;
      };
    }
    Game_Message.prototype._winterHooked = true;
  }

  // 9. Full-RAM ImageCache 240M limit (backed by zero-copy COW Core 1 cache) + O(1) incremental
  //    pixel accounting (only sorts/evicts when total pixels exceed ImageCache.limit).
  if (typeof ImageCache !== 'undefined') {
    ImageCache.limit = W.fullRamMode ? (240 * 1000 * 1000) : (24 * 1000 * 1000);
    if (!ImageCache.prototype._winterFastCacheHooked) {
      ImageCache.prototype.initialize = function() {
        this._items = {};
        this._winterTotalPixels = 0;
        this._winterAddsSinceReconcile = 0;
      };
      ImageCache.prototype.add = function(key, value) {
        var old = this._items[key];
        if (old && old._winterPx > 0) {
          this._winterTotalPixels -= old._winterPx;
          if (this._winterTotalPixels < 0) this._winterTotalPixels = 0;
        }
        var px = (value && value.width > 0 && value.height > 0) ? (value.width * value.height) : 0;
        this._items[key] = {
          bitmap: value,
          touch: Date.now(),
          key: key,
          _winterPx: px
        };
        this._winterTotalPixels = (this._winterTotalPixels || 0) + px;
        this._winterAddsSinceReconcile = (this._winterAddsSinceReconcile || 0) + 1;
        if (this._winterTotalPixels > ImageCache.limit || this._winterAddsSinceReconcile >= 64) {
          this._truncateCache();
        }
      };
      ImageCache.prototype.reserve = function(key, value, reservationId) {
        if (!this._items[key]) {
          var px = (value && value.width > 0 && value.height > 0) ? (value.width * value.height) : 0;
          this._items[key] = {
            bitmap: value,
            touch: Date.now(),
            key: key,
            _winterPx: px
          };
          this._winterTotalPixels = (this._winterTotalPixels || 0) + px;
          this._winterAddsSinceReconcile = (this._winterAddsSinceReconcile || 0) + 1;
        }
        this._items[key].reservationId = reservationId;
      };
      ImageCache.prototype._truncateCache = function() {
        var items = this._items;
        var keys = Object.keys(items);
        var total = 0;
        for (var i = 0, n = keys.length; i < n; i++) {
          var it = items[keys[i]];
          var bmp = it && it.bitmap;
          var px = (bmp && bmp.width > 0 && bmp.height > 0) ? (bmp.width * bmp.height) : 0;
          it._winterPx = px;
          total += px;
        }
        this._winterTotalPixels = total;
        this._winterAddsSinceReconcile = 0;
        if (total <= ImageCache.limit) return;

        var list = [];
        for (var j = 0; j < keys.length; j++) list.push(items[keys[j]]);
        list.sort(function(a, b) { return b.touch - a.touch; });
        var sizeLeft = ImageCache.limit;
        var kept = 0;
        for (var k = 0; k < list.length; k++) {
          var item = list[k];
          if (sizeLeft > 0 || this._mustBeHeld(item)) {
            sizeLeft -= item._winterPx;
            kept += item._winterPx;
          } else {
            delete items[item.key];
          }
        }
        this._winterTotalPixels = kept;
      };
      if (typeof ImageManager !== 'undefined' && ImageManager._imageCache && ImageManager._imageCache._items) {
        ImageManager._imageCache._truncateCache();
      }
      ImageCache.prototype._winterFastCacheHooked = true;
    }
  }

  // 10. Scene_Map.prototype.needsFadeIn: skip 24-frame black fade-in on Scene_Load cancel
  if (G.__winterPluginsLoaded && typeof Scene_Load !== 'undefined' && !Scene_Load._winterFadeHooked) {
    Scene_Load._winterLoadSucceeded = false;
    var _SL_create = Scene_Load.prototype.create;
    Scene_Load.prototype.create = function() {
      Scene_Load._winterLoadSucceeded = false;
      _SL_create.call(this);
    };
    var _SL_onLoadSuccess = Scene_Load.prototype.onLoadSuccess;
    Scene_Load.prototype.onLoadSuccess = function() {
      Scene_Load._winterLoadSucceeded = true;
      // Wave 11 B11a: silence stale H-scene/minigame SEs BEFORE SoundManager.playLoad() fires.
      if (typeof AudioManager !== 'undefined' && AudioManager && AudioManager.stopSe) {
        AudioManager.stopSe();
      }
      _SL_onLoadSuccess.apply(this, arguments);
    };
    Scene_Map.prototype.needsFadeIn = function() {
      if (SceneManager.isPreviousScene(Scene_Battle)) return true;
      if (SceneManager.isPreviousScene(Scene_Load)) {
        var loaded = !!Scene_Load._winterLoadSucceeded;
        Scene_Load._winterLoadSucceeded = false;
        return loaded;
      }
      return false;
    };
    Scene_Load._winterFadeHooked = true;
  }

  // 11. Lazy window tone & skin rasterization for closed/unattached windows (<15ms createAllWindows),
  //     transparent-window (opacity <= 0) back/frame bypass (eliminates 60-75ms Map023 spikes!),
  //     and 24-entry LRU cache of rendered back/frame Bitmaps across all Window instances.
  //     Note: createContents() stays eager so DTextPicture.hiddenWindow works unchanged.
  if (G.__winterPluginsLoaded && typeof Window !== 'undefined' && !Window.prototype._winterLazyHooked) {
    var _W_refreshAllParts = Window.prototype._refreshAllParts;
    var _W_refreshBack = Window.prototype._refreshBack;
    var _W_refreshFrame = Window.prototype._refreshFrame;
    var _W_updateTransform = Window.prototype.updateTransform;
    var _WB_updateTone = Window_Base.prototype.updateTone;

    var _winBackCache = Object.create(null);
    var _winBackOrder = [];
    var _winFrameCache = Object.create(null);
    var _winFrameOrder = [];
    var kWinCacheMax = 24;

    function _lruGet(map, order, key) {
      var v = map[key];
      if (!v) return null;
      var idx = order.indexOf(key);
      if (idx >= 0 && idx !== order.length - 1) {
        order.splice(idx, 1);
        order.push(key);
      }
      return v;
    }
    function _lruPut(map, order, key, val) {
      var idx = order.indexOf(key);
      if (idx >= 0) {
        if (idx !== order.length - 1) {
          order.splice(idx, 1);
          order.push(key);
        }
      } else {
        if (order.length >= kWinCacheMax) {
          var evict = order.shift();
          delete map[evict];
        }
        order.push(key);
      }
      map[key] = val;
    }

    // GPU-scaled cached 96x96 tinted back bitmap (100% cache hit across all dynamic popup sizes!)
    var _winBack96Cache = Object.create(null);
    var _winBack96Order = [];

    Window.prototype._refreshBack = function() {
      // Transparent window (opacity <= 0 -> _windowSpriteContainer.alpha <= 0):
      // _windowBackSprite is 100% invisible, so defer all CPU Bitmap.blt work until opacity > 0!
      if (this._windowSpriteContainer && this._windowSpriteContainer.alpha <= 0) {
        this._winterBackFrameDeferred = true;
        return;
      }
      var m = this._margin;
      var w = this._width - m * 2;
      var h = this._height - m * 2;
      var skin = this._windowskin;
      var tone = this._colorTone;
      var skinUrl = (skin && skin._url) ? skin._url : '';
      if (w > 0 && h > 0 && skin && skinUrl && skin.isReady() &&
          skin.width >= 192 && skin.height >= 192 &&
          this._windowBackSprite && this._windowBackSprite.scale) {
        var t0 = tone ? (tone[0] | 0) : 0;
        var t1 = tone ? (tone[1] | 0) : 0;
        var t2 = tone ? (tone[2] | 0) : 0;
        var k96 = skinUrl + '|' + skin.width + 'x' + skin.height + '|' + t0 + ',' + t1 + ',' + t2;
        var b96 = _lruGet(_winBack96Cache, _winBack96Order, k96);
        if (!b96) {
          b96 = new Bitmap(96, 96);
          b96.blt(skin, 0, 0, 96, 96, 0, 0, 96, 96);
          b96.blt(skin, 0, 96, 96, 96, 0, 0, 96, 96);
          if (t0 || t1 || t2) b96.adjustTone(t0, t1, t2);
          _lruPut(_winBack96Cache, _winBack96Order, k96, b96);
        }
        this._windowBackSprite.bitmap = b96;
        this._windowBackSprite.setFrame(0, 0, 96, 96);
        this._windowBackSprite.move(m, m);
        this._windowBackSprite.scale.x = w / 96;
        this._windowBackSprite.scale.y = h / 96;
        this._winterBackKey = k96;
        return;
      }
      if (this._windowBackSprite && this._windowBackSprite.scale) {
        this._windowBackSprite.scale.x = 1;
        this._windowBackSprite.scale.y = 1;
      }
      if (w > 0 && h > 0 && w <= 800 && h <= 600 && skin && skinUrl && skin.isReady()) {
        var key = skinUrl + '|' + skin.width + 'x' + skin.height + '|' + w + 'x' + h + '|' + m + '|' +
          (tone ? (tone[0] + ',' + tone[1] + ',' + tone[2]) : '0,0,0');
        if (this._winterBackKey === key && this._windowBackSprite && this._windowBackSprite.bitmap) {
          this._windowBackSprite.setFrame(0, 0, w, h);
          this._windowBackSprite.move(m, m);
          return;
        }
        var cached = _lruGet(_winBackCache, _winBackOrder, key);
        if (cached) {
          this._windowBackSprite.bitmap = cached;
          this._windowBackSprite.setFrame(0, 0, w, h);
          this._windowBackSprite.move(m, m);
          this._winterBackKey = key;
          return;
        }
        _W_refreshBack.call(this);
        if (this._windowBackSprite && this._windowBackSprite.bitmap) {
          _lruPut(_winBackCache, _winBackOrder, key, this._windowBackSprite.bitmap);
          this._winterBackKey = key;
        }
        return;
      }
      this._winterBackKey = '';
      _W_refreshBack.call(this);
    };

    Window.prototype._refreshFrame = function() {
      if (this._windowSpriteContainer && this._windowSpriteContainer.alpha <= 0) {
        this._winterBackFrameDeferred = true;
        return;
      }
      var w = this._width;
      var h = this._height;
      var skin = this._windowskin;
      var skinUrl = (skin && skin._url) ? skin._url : '';
      if (w > 0 && h > 0 && w <= 800 && h <= 600 && skin && skinUrl && skin.isReady()) {
        var key = skinUrl + '|' + skin.width + 'x' + skin.height + '|' + w + 'x' + h;
        if (this._winterFrameKey === key && this._windowFrameSprite && this._windowFrameSprite.bitmap) {
          this._windowFrameSprite.setFrame(0, 0, w, h);
          return;
        }
        var cached = _lruGet(_winFrameCache, _winFrameOrder, key);
        if (cached) {
          this._windowFrameSprite.bitmap = cached;
          this._windowFrameSprite.setFrame(0, 0, w, h);
          this._winterFrameKey = key;
          return;
        }
        _W_refreshFrame.call(this);
        if (this._windowFrameSprite && this._windowFrameSprite.bitmap) {
          _lruPut(_winFrameCache, _winFrameOrder, key, this._windowFrameSprite.bitmap);
          this._winterFrameKey = key;
        }
        return;
      }
      this._winterFrameKey = '';
      _W_refreshFrame.call(this);
    };

    Window.prototype._winterFlushParts = function() {
      if (!this._winterPartsDirty && !this._winterBackFrameDeferred) return;
      var needFull = !!this._winterPartsDirty;
      var needBackFrame = !!this._winterBackFrameDeferred &&
                          (!this._windowSpriteContainer || this._windowSpriteContainer.alpha > 0);
      if (!needFull && !needBackFrame) return;
      if (this._windowskin && this._windowskin.isReady()) {
        this._winterPartsDirty = false;
        if (this._colorTone && $gameSystem && $gameSystem.windowTone && this instanceof Window_Base) {
          var t = $gameSystem.windowTone();
          this._colorTone = [t[0], t[1], t[2]];
        }
        if (needFull) {
          this._winterBackFrameDeferred = false;
          _W_refreshAllParts.call(this);
        } else {
          this._winterBackFrameDeferred = false;
          if (this._roundWhUp) this._roundWhUp();
          this._refreshBack();
          this._refreshFrame();
        }
      }
    };

    Window.prototype._refreshAllParts = function() {
      if (this._roundWhUp) this._roundWhUp();
      this._winterPartsDirty = true;
    };

    Window.prototype.setTone = function(r, g, b) {
      var tone = this._colorTone;
      if (!tone || r !== tone[0] || g !== tone[1] || b !== tone[2]) {
        this._colorTone = [r, g, b];
        this._winterPartsDirty = true;
      }
    };

    Window.prototype.updateTransform = function() {
      if (!this.visible || !(this._openness > 0)) {
        if (this._windowContentsSprite) this._windowContentsSprite.visible = false;
        if (this._windowCursorSprite) this._windowCursorSprite.visible = false;
        if (this._downArrowSprite) this._downArrowSprite.visible = false;
        if (this._upArrowSprite) this._upArrowSprite.visible = false;
        if (this._windowPauseSignSprite) this._windowPauseSignSprite.visible = false;
        return;
      }
      if (this._winterPartsDirty ||
          (this._winterBackFrameDeferred &&
           (!this._windowSpriteContainer || this._windowSpriteContainer.alpha > 0))) {
        this._winterFlushParts();
      }
      var cr = this._cursorRect;
      if ((cr && cr.width > 0 && cr.height > 0) ||
          (this._windowCursorSprite && this._windowCursorSprite.visible)) {
        this._updateCursor();
      }
      if (this.downArrowVisible || this.upArrowVisible ||
          (this._downArrowSprite && this._downArrowSprite.visible) ||
          (this._upArrowSprite && this._upArrowSprite.visible)) {
        this._updateArrows();
      }
      if (this.pause || this._pauseSignToTail ||
          (this._windowPauseSignSprite && this._windowPauseSignSprite.visible)) {
        this._updatePauseSign();
      }
      this._updateContents();
      PIXI.Container.prototype.updateTransform.call(this);
    };

    Window_Base.prototype.updateTone = function() {
      if (this._openness <= 0 && !this._opening) return;
      if (this._windowSpriteContainer && this._windowSpriteContainer.alpha <= 0) return;
      _WB_updateTone.call(this);
    };

    // Reuse same-size contents Bitmap via .clear() instead of allocating a new Canvas2D + GPU texture,
    // while preserving Moji_outline / plugin-hooked default outlineColor & outlineWidth!
    if (Window_Base.prototype.createContents && !Window_Base.prototype._winterReuseContentsHooked) {
      var _WB_createContents = Window_Base.prototype.createContents;
      Window_Base.prototype.createContents = function() {
        var cw = Math.max(this.contentsWidth() || 0, 1);
        var ch = Math.max(this.contentsHeight() || 0, 1);
        if (this.contents && !this.contents._url &&
            this.contents.width === cw && this.contents.height === ch &&
            this._winterBaseOutlineColor !== undefined) {
          this.contents.clear();
          this.contents.outlineColor = this._winterBaseOutlineColor;
          this.contents.outlineWidth = this._winterBaseOutlineWidth;
          this.contents.fontItalic = false;
          this.contents.paintOpacity = 255;
          this.contents.smooth = true;
          this.resetFontSettings();
          return;
        }
        _WB_createContents.call(this);
        if (this.contents) {
          this._winterBaseOutlineColor = this.contents.outlineColor;
          this._winterBaseOutlineWidth = this.contents.outlineWidth;
        }
      };
      Window_Base.prototype._winterReuseContentsHooked = true;
    }

    // Lazy Window_MessageEx(1..10) & lazy sub-windows preserving 100% FTKR_ExMessageWindow2 +
    // MessageWindowPopup invariants (eliminates 50 eager windows & 88 createContents on map transfer).
    if (typeof Window_MessageEx !== 'undefined' && typeof FTKR !== 'undefined' && FTKR.EMW &&
        !Window_MessageEx.prototype._winterLazyExHooked) {
      // Preserve exact GraphicalDesignMode (`data/ContainerProperties.json`) vanilla WindowLayer
      // child indices (`Chronus=0`, `Ex(k)=base+(k-1)*5+{0..4}`, `Message(0)=51`, `ScrollText=56`)
      // while keeping Window_MessageEx(1..10) & their 4 sub-windows lazily instantiated.
      if (typeof PIXI !== 'undefined' && PIXI.Container &&
          typeof PIXI.Container.prototype.loadContainerInfo === 'function' &&
          !PIXI.Container.prototype._winterVanillaIdxHooked) {
        var _PC_loadContainerInfo = PIXI.Container.prototype.loadContainerInfo;
        PIXI.Container.prototype.loadContainerInfo = function() {
          var vIdx = this._winterVanillaWinIdx;
          var par = this.parent;
          if (vIdx !== undefined && par && typeof par.getChildIndex === 'function') {
            var origGetIdx = par.getChildIndex;
            var self = this;
            par.getChildIndex = function(child) {
              if (child === self) return vIdx;
              return origGetIdx.call(this, child);
            };
            try {
              return _PC_loadContainerInfo.call(this);
            } finally {
              par.getChildIndex = origGetIdx;
            }
          }
          return _PC_loadContainerInfo.call(this);
        };
        PIXI.Container.prototype._winterVanillaIdxHooked = true;
      }
      if (typeof Scene_Base !== 'undefined' && Scene_Base.prototype.addWindow &&
          !Scene_Base.prototype._winterVanillaAddWinHooked) {
        var _SB_addWindow = Scene_Base.prototype.addWindow;
        Scene_Base.prototype.addWindow = function(child) {
          if (child && this._winterExNextVanillaIdx !== undefined &&
              child._winterVanillaWinIdx === undefined) {
            child._winterVanillaWinIdx = this._winterExNextVanillaIdx++;
          }
          return _SB_addWindow.call(this, child);
        };
        Scene_Base.prototype._winterVanillaAddWinHooked = true;
      }
      function _winterInsertWindowByVanillaIdx(wl, child, vIdx) {
        child._winterVanillaWinIdx = vIdx;
        var chs = wl.children;
        var pos = chs.length;
        for (var k = 0; k < chs.length; k++) {
          var c = chs[k];
          var cv = (c && c._winterVanillaWinIdx !== undefined) ? c._winterVanillaWinIdx : k;
          if (cv > vIdx) { pos = k; break; }
        }
        wl.addChildAt(child, pos);
        if (typeof child.loadContainerInfo === 'function') {
          child.loadContainerInfo();
        }
      }

      Window_MessageEx.prototype.createSubWindows = function() {
        this._goldWindow = null;
        this._choiceWindow = null;
        this._numberWindow = null;
        this._itemWindow = null;
        if (typeof Imported !== 'undefined' && Imported.YEP_MessageCore && typeof Window_NameBoxEx !== 'undefined') {
          this._nameWindow = new Window_NameBoxEx(this, this._windowId);
          FTKR.EMW.nameWindows[this._windowId] = this._nameWindow;
          if (SceneManager._scene && SceneManager._scene.addChild) {
            SceneManager._scene.addChild(this._nameWindow);
          }
        }
      };
      Window_MessageEx.prototype._winterAttachSubWindow = function(sub, subOffset) {
        if (!sub) return sub;
        var sc = (typeof SceneManager !== 'undefined') ? SceneManager._scene : null;
        if (sc && sc._windowLayer && !sub.parent) {
          var base = (sc._winterExBaseIdx !== undefined) ? sc._winterExBaseIdx : 0;
          var vIdx = base + (this._windowId - 1) * 5 + (subOffset || 1);
          _winterInsertWindowByVanillaIdx(sc._windowLayer, sub, vIdx);
        }
        return sub;
      };
      Window_MessageEx.prototype._winterEnsureGold = function() {
        if (!this._goldWindow) {
          this._goldWindow = new Window_Gold(0, 0);
          this._goldWindow.x = Graphics.boxWidth - this._goldWindow.width;
          this._goldWindow.y = this.y > 0 ? 0 : Graphics.boxHeight - this._goldWindow.height;
          this._goldWindow.openness = 0;
          this._winterAttachSubWindow(this._goldWindow, 1);
        }
        return this._goldWindow;
      };
      Window_MessageEx.prototype._winterEnsureChoice = function() {
        if (!this._choiceWindow) {
          // Window_Command.initialize calls windowWidth()->maxChoiceWidth()->textWidthEx()->
          // this.contents.height BEFORE Window.initialize creates _windowContentsSprite.
          // Vanilla MV constructs Window_ChoiceListEx at scene start while _choices is [].
          var gm = this._gameMessage;
          var savedChoices = gm ? gm._choices : null;
          if (gm && savedChoices && savedChoices.length > 0) gm._choices = [];
          try {
            this._choiceWindow = new Window_ChoiceListEx(this, this._windowId);
          } finally {
            if (gm && savedChoices) gm._choices = savedChoices;
          }
          this._winterAttachSubWindow(this._choiceWindow, 2);
        }
        return this._choiceWindow;
      };
      Window_MessageEx.prototype._winterEnsureNumber = function() {
        if (!this._numberWindow) {
          this._numberWindow = new Window_NumberInputEx(this, this._windowId);
          this._winterAttachSubWindow(this._numberWindow, 3);
        }
        return this._numberWindow;
      };
      Window_MessageEx.prototype._winterEnsureItem = function() {
        if (!this._itemWindow) {
          this._itemWindow = new Window_EventItemEx(this, this._windowId);
          this._winterAttachSubWindow(this._itemWindow, 4);
        }
        return this._itemWindow;
      };
      Window_MessageEx.prototype.subWindows = function() {
        var out = [];
        if (this._goldWindow) out.push(this._goldWindow);
        if (this._choiceWindow) out.push(this._choiceWindow);
        if (this._numberWindow) out.push(this._numberWindow);
        if (this._itemWindow) out.push(this._itemWindow);
        return out;
      };
      Window_MessageEx.prototype.isAnySubWindowActive = function() {
        return !!((this._choiceWindow && this._choiceWindow.active) ||
                  (this._numberWindow && this._numberWindow.active) ||
                  (this._itemWindow && this._itemWindow.active));
      };
      Window_MessageEx.prototype.updatePlacement = function() {
        if (typeof Yanfly === 'undefined' || !Yanfly.Message) {
          this.x = 0;
        }
        if (this._gameMessage.windowWidth()) {
          this.width = this._gameMessage.windowWidth();
        }
        if (this._gameMessage.windowHeightLine()) {
          this.height = this.fittingHeight(this._gameMessage.windowHeightLine());
        }
        this._positionType = this._gameMessage.positionType();
        this.y = this._positionType * (Graphics.boxHeight - this.height) / 2;
        if (this._goldWindow) {
          this._goldWindow.y = this.y > 0 ? 0 : Graphics.boxHeight - this._goldWindow.height;
        }
        var posiX = this._gameMessage.windowPositionX();
        if (posiX) this.x = posiX * (Graphics.boxWidth - this.width) / 2;
        if (this.isPopup && this.isPopup()) {
          this.updatePlacementPopup();
        }
      };
      Window_MessageEx.prototype.terminateMessage = function() {
        this._gameMessage.lastText();
        if (this._gameMessage.canClose()) {
          if (typeof Imported !== 'undefined' && Imported.YEP_MessageCore && this._nameWindow) {
            this._nameWindow.deactivate();
          }
          this.close();
          if (this._goldWindow) this._goldWindow.close();
          this._gameMessage.clear();
        } else {
          this.deactivate();
        }
      };
      Window_MessageEx.prototype.startInput = function() {
        if (this._gameMessage.isChoice()) {
          this._winterEnsureChoice().start();
          return true;
        } else if (this._gameMessage.isNumberInput()) {
          this._winterEnsureNumber().start();
          return true;
        } else if (this._gameMessage.isItemChoice()) {
          this._winterEnsureItem().start();
          return true;
        }
        return false;
      };
      var _WMEx_procEsc = Window_MessageEx.prototype.processEscapeCharacter;
      Window_MessageEx.prototype.processEscapeCharacter = function(code, textState) {
        if (code === '$') {
          var gw = this._winterEnsureGold();
          gw.y = this.y > 0 ? 0 : Graphics.boxHeight - gw.height;
          gw.open();
          return;
        }
        _WMEx_procEsc.call(this, code, textState);
      };
      if (Window_MessageEx.prototype.updatePlacementPopup) {
        Window_MessageEx.prototype.updatePlacementPopup = function() {
          this.setPopupPosition(this.getPopupTargetCharacter());
          if (this._gameMessage.isChoice()) {
            this._winterEnsureChoice().updatePlacementPopup();
          }
          if (this._numberWindow || this._gameMessage.isNumberInput()) {
            this._winterEnsureNumber().updatePlacementPopup();
          }
          if (this._nameWindow && typeof this._nameWindow.updatePlacementPopup === 'function') {
            this._nameWindow.updatePlacementPopup();
          }
        };
      }
      if (Window_MessageEx.prototype.processVirtual) {
        var _WMEx_procVirt = Window_MessageEx.prototype.processVirtual;
        Window_MessageEx.prototype.processVirtual = function() {
          if (typeof $gameSystem !== 'undefined' && $gameSystem &&
              $gameSystem.getPopupSubWindowPosition && $gameSystem.getPopupSubWindowPosition() === 2) {
            var chs = this._gameMessage.choices();
            if (chs) this._winterEnsureChoice();
            if (this._gameMessage.numInputMaxDigits()) this._winterEnsureNumber();
          }
          return _WMEx_procVirt.call(this);
        };
      }

      var _installLazySceneEx = function(SceneCtor) {
        if (!SceneCtor || !SceneCtor.prototype || !SceneCtor.prototype.createMessageExWindowAll) return;
        SceneCtor.prototype._winterEnsureExWindow = function(windowId) {
          windowId = windowId | 0;
          if (!this._messageExWindows || windowId <= 0 || windowId > (this._winterExWinMax || 10)) {
            return null;
          }
          if (this._messageExWindows[windowId]) return this._messageExWindows[windowId];
          if (!this._windowLayer) return null;
          var win = new Window_MessageEx(windowId);
          this._messageExWindows[windowId] = win;
          $gameMessageEx.window(windowId)._window_MessageEx = win;
          var base = (this._winterExBaseIdx !== undefined) ? this._winterExBaseIdx : 0;
          var vIdx = base + (windowId - 1) * 5;
          _winterInsertWindowByVanillaIdx(this._windowLayer, win, vIdx);
          if (this._messageWindow && this._messageWindow._hideByMessageWindowHidden) {
            win.hide();
          }
          return win;
        };
        SceneCtor.prototype.createMessageExWindowAll = function() {
          this._messageExWindows = [];
          var number = (this.readMapMeta && this.readMapMeta()) || FTKR.EMW.exwindowNum;
          this._winterExWinMax = number;
          var base = (this._windowLayer && this._windowLayer.children)
            ? this._windowLayer.children.length : 0;
          this._winterExBaseIdx = base;
          this._winterExNextVanillaIdx = base + number * 5;
          if (typeof $gameMessageEx !== 'undefined' && $gameMessageEx && $gameMessageEx._data) {
            for (var i = 1; i <= number; i++) {
              var gm = $gameMessageEx._data[i];
              if (!gm) continue;
              $gameMessageEx.window(i);
              gm._window_MessageEx = null;
              if (FTKR.EMW.scene && FTKR.EMW.scene.startTerminate) {
                gm.terminate();
              } else {
                gm.firstText();
              }
              if (gm.isBusyBase && gm.isBusyBase()) {
                this._winterEnsureExWindow(i);
              }
            }
          }
        };
      };
      if (typeof Scene_Map !== 'undefined') _installLazySceneEx(Scene_Map);
      if (typeof Scene_Battle !== 'undefined') _installLazySceneEx(Scene_Battle);
      // Guard MessageWindowHidden.js hideAllWindow/showAllWindow against lazy null _window_MessageEx.
      if (typeof Window_Message !== 'undefined') {
        var _lazyNoopWin = { hide: function() {}, show: function() {} };
        var _wrapMsgHidden = function(origFn) {
          return function() {
            var patched = null;
            if (typeof $gameMessageEx !== 'undefined' && $gameMessageEx && $gameMessageEx._data) {
              var arr = $gameMessageEx._data;
              for (var i = 1; i < arr.length; i++) {
                if (arr[i] && !arr[i]._window_MessageEx) {
                  arr[i]._window_MessageEx = _lazyNoopWin;
                  if (!patched) patched = [];
                  patched.push(arr[i]);
                }
              }
            }
            try {
              return origFn.apply(this, arguments);
            } finally {
              if (patched) {
                for (var j = 0; j < patched.length; j++) {
                  if (patched[j]._window_MessageEx === _lazyNoopWin) {
                    patched[j]._window_MessageEx = null;
                  }
                }
              }
            }
          };
        };
        if (Window_Message.prototype.hideAllWindow) {
          Window_Message.prototype.hideAllWindow = _wrapMsgHidden(Window_Message.prototype.hideAllWindow);
        }
        if (Window_Message.prototype.showAllWindow) {
          Window_Message.prototype.showAllWindow = _wrapMsgHidden(Window_Message.prototype.showAllWindow);
        }
      }
      Window_MessageEx.prototype._winterLazyExHooked = true;
    }

    Window.prototype._winterLazyHooked = true;
  }

  // 12. Sprite_Picture optimizations, DTextPicture +2px outline margin & content-key caching,
  //     and PictureAnimation ghost-sequence guard + Nupu_AnimeSetter nested path resolution
  //     + Core 1 async frame 1..N-1 decode.
  if (G.__winterPluginsLoaded && typeof Sprite_Picture !== 'undefined' && !Sprite_Picture.prototype._winterWave1Hooked) {
    if (Sprite_Picture.prototype._processText) {
      var _SP_processText = Sprite_Picture.prototype._processText;
      Sprite_Picture.prototype._processText = function(bitmap) {
        _SP_processText.call(this, bitmap);
        if (!(bitmap instanceof Bitmap) && bitmap && typeof bitmap.width === 'number') {
          var ow = (bitmap.outlineWidth !== undefined)
            ? bitmap.outlineWidth
            : (this.hiddenWindow && this.hiddenWindow.contents ? this.hiddenWindow.contents.outlineWidth : 4);
          if (ow > 0) {
            bitmap.width = Math.ceil(bitmap.width + 2);
          }
        }
      };
    }

    // Key D_TEXT pictures by rendered content so unchanged text reuses its existing Bitmap/texture.
    if (typeof Game_Picture !== 'undefined' && !Game_Picture.prototype._winterDTextKeyHooked) {
      function makeDTextContentKey(info) {
        if (!info) return '';
        var key = '__dtext|' + String(info.value || '') +
          '|' + String(info.size || 0) +
          '|' + String(info.align || 0) +
          '|' + String(info.color || '') +
          '|' + String(info.font || '') +
          '|' + (info.windowFrame ? '1' : '0') +
          '|' + (info.realTime ? '1' : '0') +
          '|' + String(info.originalValue || '') +
          '|' + (Array.isArray(info.usingVariables) ? info.usingVariables.join(',') : '');
        if (info.windowFrame && $gameSystem && $gameSystem.windowTone) {
          key += '|' + String($gameSystem.windowTone());
        }
        return key;
      }
      var _GP_show = Game_Picture.prototype.show;
      Game_Picture.prototype.show = function(name, origin, x, y, scaleX, scaleY, opacity, blendMode) {
        _GP_show.apply(this, arguments);
        if (this.dTextInfo) {
          this._name = makeDTextContentKey(this.dTextInfo);
        }
      };
      if (typeof Game_Screen !== 'undefined' && Game_Screen.prototype.showPicture &&
          !Game_Screen.prototype._winterDTextNoopHooked) {
        var _GS_showPicture = Game_Screen.prototype.showPicture;
        Game_Screen.prototype.showPicture = function(pictureId, name, origin, x, y, scaleX, scaleY, opacity, blendMode) {
          if (!name && this.dPictureFileName == null && this.isSettingDText && this.isSettingDText()) {
            var rid = this.realPictureId ? this.realPictureId(pictureId) : pictureId;
            var cur = this._pictures ? this._pictures[rid] : null;
            if (cur && cur.dTextInfo && cur._duration === 0 && cur._toneDuration === 0 &&
                cur._rotationSpeed === 0 && cur._angle === 0 && !cur._tone &&
                !cur._animationFlg && !cur._shake && !(cur._shakeDuration > 0) &&
                !(cur._spinDuration > 0) &&
                cur._origin === origin && cur._x === x && cur._y === y &&
                cur._scaleX === scaleX && cur._scaleY === scaleY &&
                cur._opacity === opacity && cur._blendMode === blendMode) {
              var candKey = makeDTextContentKey(this.getDTextPictureInfo());
              if (cur._name === candKey) {
                this.clearDTextPicture();
                return;
              }
            }
          }
          _GS_showPicture.apply(this, arguments);
        };
        Game_Screen.prototype._winterDTextNoopHooked = true;
      }
      if (Game_Picture.prototype.updateDTextVariable) {
        var _GP_updDText = Game_Picture.prototype.updateDTextVariable;
        Game_Picture.prototype.updateDTextVariable = function() {
          _GP_updDText.call(this);
          if (this.dTextInfo) {
            this._name = makeDTextContentKey(this.dTextInfo);
          }
        };
      }
      Game_Picture.prototype._winterDTextKeyHooked = true;
    }

    if (Sprite_Picture.prototype.loadAnimationBitmap) {
      var _SP_loadBitmap = Sprite_Picture.prototype.loadBitmap;
      Sprite_Picture.prototype.loadBitmap = function() {
        this._winterLastReadyBmp = null;
        _SP_loadBitmap.apply(this, arguments);
      };

      Sprite_Picture.prototype.loadAnimationBitmap = function() {
        var pic = this.picture();
        var cellNumber = pic ? pic.cellNumber() : 1;
        var cellDigit = cellNumber.toString().length;
        this._bitmaps = [this.bitmap];
        this._winterLastReadyBmp = null;
        if (cellNumber > 1 && this._pictureName) {
          var prefix = this._pictureName.substr(0, this._pictureName.length - cellDigit);
          var firstFrame = prefix + (1).padZero(cellDigit);
          if (!W.vfsImageExists(resolvePicturePath(firstFrame))) {
            pic._cellNumber = 1;
            this._bitmapReady = false;
            return;
          }
          for (var i = 1; i < cellNumber; i++) {
            var filename = prefix + i.padZero(cellDigit);
            if (!W.vfsImageExists(resolvePicturePath(filename))) {
              pic._cellNumber = i;
              break;
            }
            G.__winterAsyncImgNext = true;
            this._bitmaps[i] = ImageManager.loadPicture(filename);
            G.__winterAsyncImgNext = false;
          }
        }
        this._bitmapReady = false;
      };

      // Frame 0 is synchronously ready; never stall display waiting for Core 1 frames 1..N-1.
      Sprite_Picture.prototype.isBitmapReady = function() {
        return !!(this.bitmap && this.bitmap.isReady());
      };

      var _SP_updateAnimFrame = Sprite_Picture.prototype.updateAnimationFrame;
      Sprite_Picture.prototype.updateAnimationFrame = function(sprite, cellCount) {
        var pic = this.picture();
        if (pic && (pic.direction() === '連番' || pic.direction() === 'N') &&
            this._bitmaps && this._bitmaps.length > 0) {
          var idx = Math.max(0, Math.min(cellCount | 0, this._bitmaps.length - 1));
          var target = this._bitmaps[idx];
          if (!target || !target.isReady()) {
            target = (this._winterLastReadyBmp && this._winterLastReadyBmp.isReady())
              ? this._winterLastReadyBmp : this._bitmaps[0];
          } else {
            this._winterLastReadyBmp = target;
          }
          if (target && target.isReady()) {
            sprite.bitmap = target;
            sprite.setFrame(0, 0, sprite.bitmap.width, sprite.bitmap.height);
          }
          return;
        }
        _SP_updateAnimFrame.call(this, sprite, cellCount);
      };
    }

    Sprite_Picture.prototype._winterWave1Hooked = true;
  }

  // 13. Precompiled JS closure caches (`_winterExprFnCache` / `_winterStmtFnCache`, bounded at 2048)
  //     + exact TouchInput fast paths for command111, command122, command119, and command355.
  if (G.__winterPluginsLoaded && typeof Game_Interpreter !== 'undefined' && !Game_Interpreter.prototype._winterFastEvalHooked) {
    var kFastCond111 = {
      'TouchInput.isTriggered();': function() { return TouchInput.isTriggered(); },
      'TouchInput.isTriggered()':  function() { return TouchInput.isTriggered(); },
      'TouchInput.isCancelled();': function() { return TouchInput.isCancelled(); },
      'TouchInput.isCancelled()':  function() { return TouchInput.isCancelled(); },
      'TouchInput.isPressed();':   function() { return TouchInput.isPressed(); },
      'TouchInput.isPressed()':    function() { return TouchInput.isPressed(); },
      'TouchInput.wheelY < 0':     function() { return TouchInput.wheelY < 0; },
      'TouchInput.wheelY > 0':     function() { return TouchInput.wheelY > 0; }
    };
    var kFastOp122 = {
      'TouchInput.mouseX': function() { return TouchInput.mouseX; },
      'TouchInput.mouseY': function() { return TouchInput.mouseY; }
    };
    var kFnCacheLimit = 2048;
    var exprFnCache = Object.create(null);
    var exprFnCount = 0;
    var stmtFnCache = Object.create(null);
    var stmtFnCount = 0;
    G._winterExprFnCache = exprFnCache;
    G._winterStmtFnCache = stmtFnCache;

    function getCompiledExprFn(raw) {
      if (typeof raw !== 'string') return null;
      var cached = exprFnCache[raw];
      if (cached !== undefined) return cached || null;
      if (exprFnCount >= kFnCacheLimit) {
        exprFnCache = Object.create(null);
        exprFnCount = 0;
        G._winterExprFnCache = exprFnCache;
      }
      var body = raw.replace(/[\s;]+$/, '');
      var fn = null;
      if (body.length > 0) {
        try {
          fn = new Function('return (' + body + ');');
        } catch (_e) {
          fn = null;
        }
      }
      exprFnCache[raw] = fn || false;
      exprFnCount++;
      return fn;
    }

    function getCompiledStmtFn(script) {
      if (typeof script !== 'string') return null;
      var cached = stmtFnCache[script];
      if (cached !== undefined) return cached || null;
      if (stmtFnCount >= kFnCacheLimit) {
        stmtFnCache = Object.create(null);
        stmtFnCount = 0;
        G._winterStmtFnCache = stmtFnCache;
      }
      var fn = null;
      try {
        fn = new Function(script);
      } catch (_e) {
        fn = null;
      }
      stmtFnCache[script] = fn || false;
      stmtFnCount++;
      return fn;
    }

    var _GI_cmd111 = Game_Interpreter.prototype.command111;
    Game_Interpreter.prototype.command111 = function() {
      if (this._params && this._params[0] === 12) {
        var raw = this._params[1];
        var fn = kFastCond111[raw] || getCompiledExprFn(raw);
        if (fn) {
          var result = false;
          try {
            result = !!fn.call(this);
          } catch (e) {
            result = false;
            if (typeof Yanfly !== 'undefined' && Yanfly.Util && Yanfly.Util.displayError) {
              Yanfly.Util.displayError(e, raw, 'CONDITIONAL BRANCH SCRIPT ERROR');
            }
          }
          this._branch[this._indent] = result;
          if (result === false) this.skipBranch();
          return true;
        }
      }
      return _GI_cmd111.call(this);
    };

    var _GI_cmd122 = Game_Interpreter.prototype.command122;
    Game_Interpreter.prototype.command122 = function() {
      if (this._params && this._params[3] === 4) {
        var raw = this._params[4];
        var fn = kFastOp122[raw] || getCompiledExprFn(raw);
        if (fn) {
          var value = 0;
          try {
            value = fn.call(this);
          } catch (e) {
            value = 0;
            if (typeof Yanfly !== 'undefined' && Yanfly.Util && Yanfly.Util.displayError) {
              Yanfly.Util.displayError(e, raw, 'CONTROL VARIABLE SCRIPT ERROR');
            }
          }
          for (var i = this._params[0]; i <= this._params[1]; i++) {
            this.operateVariable(i, this._params[2], value);
          }
          return true;
        }
      }
      return _GI_cmd122.call(this);
    };

    if (Game_Interpreter.prototype.command119) {
      // Preserve vanilla RPG Maker MV 1.6.1 command119 1-frame yield on both forward and
      // backward label jumps (matching vanilla bare `return;`) so same-frame parallel listeners
      // (e.g. CE0163 -> Sw[78]=ON -> CE0168) never observe stale TouchInput.isTriggered().
      Game_Interpreter.prototype.command119 = function() {
        var labelName = this._params[0];
        var list = this._list;
        for (var i = 0, n = list.length; i < n; i++) {
          var command = list[i];
          if (command.code === 118 && command.parameters[0] === labelName) {
            this.jumpTo(i);
            return false;
          }
        }
        return true;
      };
    }

    if (Game_Interpreter.prototype.command355) {
      var _GI_cmd355 = Game_Interpreter.prototype.command355;
      Game_Interpreter.prototype.command355 = function() {
        var startIdx = this._index;
        var script = this.currentCommand().parameters[0] + '\n';
        while (this.nextEventCode() === 655) {
          this._index++;
          script += this.currentCommand().parameters[0] + '\n';
        }
        var fn = getCompiledStmtFn(script);
        if (fn) {
          try {
            fn.call(this);
          } catch (e) {
            if (typeof Yanfly !== 'undefined' && Yanfly.Util && Yanfly.Util.displayError) {
              Yanfly.Util.displayError(e, script, 'SCRIPT CALL ERROR');
            }
          }
          return true;
        }
        this._index = startIdx;
        return _GI_cmd355.call(this);
      };
    }

    // Deferred PictureZIndex sort helper: skips unchanged Z values and sorts ONCE per frame
    // instead of sorting all 101 picture children on every PictureZIndex command (49x/room switch!).
    function _winterApplyPictureZIndex(args) {
      if (!$gameSystem) return;
      var pzi = $gameSystem.PictureZIndex;
      if (!pzi) pzi = $gameSystem.PictureZIndex = {};
      var zIndex = pzi.zIndex;
      if (!zIndex) zIndex = pzi.zIndex = [];
      var spriteset = (SceneManager && SceneManager._scene) ? SceneManager._scene._spriteset : null;
      var a0 = String(args[0] || '');
      if (a0.toLowerCase() !== 'reset') {
        var pid = +a0;
        var nv = +args[1];
        if (zIndex[pid] === nv) return;
        zIndex[pid] = nv;
        if (spriteset && spriteset._pictureContainer) {
          spriteset._pictureContainer._winterZDirty = true;
        }
      } else {
        if (zIndex.length === 0) return;
        pzi.zIndex = [];
        if (spriteset && spriteset._pictureContainer) {
          spriteset._pictureContainer._winterZDirty = true;
        }
      }
    }
    G._winterFlushPictureZSort = function(spriteset) {
      if (!spriteset || !spriteset._pictureContainer || !spriteset._pictureContainer._winterZDirty) return;
      spriteset._pictureContainer._winterZDirty = false;
      var pzi = $gameSystem && $gameSystem.PictureZIndex;
      var zIndex = (pzi && pzi.zIndex) ? pzi.zIndex : null;
      if (zIndex && zIndex.length > 0) {
        spriteset._pictureContainer.children.sort(function(a, b) {
          var az = zIndex[a._pictureId] || a._pictureId || 0;
          var bz = zIndex[b._pictureId] || b._pictureId || 0;
          return az - bz;
        });
      } else {
        spriteset._pictureContainer.children.sort(function(a, b) {
          return (a._pictureId || 0) - (b._pictureId || 0);
        });
      }
      spriteset._pictureContainer._winterPicGen = -1;
    };

    // Fast-path hot pluginCommand dispatch (PictureZIndex, PA_*, D_TEXT, D_TEXT_SETTING,
    // P_CALL_CE/SWITCH/REMOVE, idle EMW_メッセージウィンドウ強制終了) bypassing 25+ plugin wrappers.
    var _GI_pcFastOrig = Game_Interpreter.prototype.pluginCommand;
    Game_Interpreter.prototype.pluginCommand = function(command, args) {
      if (command === 'PictureZIndex' || command === 'picturezindex') {
        var joined = (args && args.length > 0) ? args.join(' ') : '';
        if (joined.indexOf('\\') < 0) {
          _winterApplyPictureZIndex(args);
          return;
        }
      } else if (command === 'PA_INIT' || command === 'PA_START' || command === 'PA_START_LOOP' ||
                 command === 'PA_STOP' || command === 'PA_STOP_FORCE' ||
                 command === 'PA_SET_CELL' || command === 'PA_PROG_CELL' ||
                 command === 'PA_SET_VARIABLE' || command === 'PA_SOUND' ||
                 (typeof command === 'string' &&
                  (command.indexOf('ピクチャのアニメーション') === 0 ||
                   command.indexOf('ピクチャのループアニメーション') === 0))) {
        if (typeof $gameScreen !== 'undefined' && $gameScreen) {
          var paNoEsc = true;
          if (args) {
            for (var pai = 0; pai < args.length; pai++) {
              if (typeof args[pai] === 'string' && args[pai].indexOf('\\') >= 0) {
                paNoEsc = false;
                break;
              }
            }
          }
          if (paNoEsc && args) {
            if (command === 'PA_INIT' && $gameScreen.setPicturesAnimation) {
              var cn = parseInt(args[0], 10) || 0;
              if (cn < 1) cn = 1; else if (cn > 200) cn = 200;
              var fn = parseInt(args[1], 10) || 0;
              if (fn < 1) fn = 1; else if (fn > 9999) fn = 9999;
              var dr = (args[2] ? String(args[2]).toUpperCase() : '') || '縦';
              var fd = parseInt(args[3], 10) || 0;
              if (fd < 0) fd = 0; else if (fd > 9999) fd = 9999;
              $gameScreen.setPicturesAnimation(cn, fn, dr, fd);
              return;
            }
            if (command === 'PA_START' || command === 'PA_START_LOOP') {
              var pMax = $gameScreen.maxPictures();
              var pNum = parseInt(args[0], 10) || 0;
              if (pNum < 1) pNum = 1; else if (pNum > pMax) pNum = pMax;
              var aType = parseInt(args[1], 10) || 0;
              if (aType < 1) aType = 1; else if (aType > 3) aType = 3;
              var cArr;
              if (args[2]) {
                var spC = String(args[2]).split(',');
                cArr = new Array(spC.length);
                for (var ci = 0; ci < spC.length; ci++) {
                  var cv = parseInt(spC[ci], 10) || 0;
                  cArr[ci] = cv < 1 ? 1 : (cv > 200 ? 200 : cv);
                }
              } else {
                cArr = [1];
              }
              var pObj = $gameScreen.picture(pNum);
              if (pObj && pObj.startAnimationFrame) {
                pObj.startAnimationFrame(aType, command === 'PA_START_LOOP', cArr);
              }
              return;
            }
            if (command === 'PA_STOP' || command === 'PA_STOP_FORCE') {
              var pMax2 = $gameScreen.maxPictures();
              var pNum2 = parseInt(args[0], 10) || 0;
              if (pNum2 < 1) pNum2 = 1; else if (pNum2 > pMax2) pNum2 = pMax2;
              var pObj2 = $gameScreen.picture(pNum2);
              if (pObj2 && pObj2.stopAnimationFrame) {
                pObj2.stopAnimationFrame(command === 'PA_STOP_FORCE');
              }
              return;
            }
          }
        }
        if (this.pluginCommandPictureAnimation) {
          this.pluginCommandPictureAnimation(command, args);
          return;
        }
      } else if ((command === 'D_TEXT' || command === 'DText') && args && args.length >= 2 &&
                 typeof TranslationManager === 'undefined' &&
                 typeof $gameScreen !== 'undefined' && $gameScreen &&
                 typeof $gameVariables !== 'undefined' && $gameVariables) {
        var rawSzD = String(args[args.length - 1] || '');
        if (/^\d+$/.test(rawSzD)) {
          var rawJoinD = (args.length === 2) ? String(args[0] || '') : args.slice(0, args.length - 1).join(' ');
          var rawTD = W.transformText(rawJoinD);
          if (rawTD.indexOf('\\') < 0) {
            var szD = parseInt(rawSzD, 10);
            $gameScreen.dUsingVariables = ($gameScreen.dUsingVariables || []);
            $gameScreen.dTextValue = ($gameScreen.dTextValue || '') + rawTD + '\n';
            $gameScreen.dTextOriginal = ($gameScreen.dTextOriginal || '') + rawTD + '\n';
            $gameScreen.dTextSize = szD;
            return;
          }
        }
      } else if (command === 'D_TEXT_SETTING' && args && args.length >= 2 &&
                 typeof $gameScreen !== 'undefined' && $gameScreen) {
        var sub = String(args[0] || '');
        var val = String(args[1] || '');
        if (sub.indexOf('\\') < 0 && val.indexOf('\\') < 0) {
          var subU = sub.toUpperCase();
          if (subU === 'FONT' && args.length === 2) {
            if ($gameScreen.setDtextFont) $gameScreen.setDtextFont(val);
            return;
          } else if (subU === 'REAL_TIME') {
            $gameScreen.dTextRealTime = (val.toUpperCase() === 'ON');
            return;
          } else if (subU === 'WINDOW') {
            $gameScreen.dWindowFrame = (val.toUpperCase() === 'ON');
            return;
          } else if (subU === 'BG_COLOR' && args.length === 2) {
            $gameScreen.dTextBackColor = val;
            return;
          } else if (subU === 'ALIGN' && args.length === 2) {
            var alignMap = Game_Interpreter.textAlignMapper;
            if (!isNaN(val)) {
              $gameScreen.dTextAlign = Math.max(0, Math.min(2, parseInt(val, 10) || 0));
              return;
            } else if (alignMap && alignMap[val.toUpperCase()] !== undefined) {
              $gameScreen.dTextAlign = alignMap[val.toUpperCase()];
              return;
            }
          }
        }
      } else if ((command === 'P_CALL_CE' || command === 'P_CALL_SWITCH') && args && args.length >= 2 &&
                 typeof $gameScreen !== 'undefined' && $gameScreen && $gameScreen.setPictureCallCommon) {
        var s0 = String(args[0] || ''), s1 = String(args[1] || ''), s2 = args.length > 2 ? String(args[2] || '') : '1';
        if (s0.indexOf('\\') < 0 && s1.indexOf('\\') < 0 && s2.indexOf('\\') < 0 &&
            /^\d+$/.test(s0) && /^\d+$/.test(s1) && /^\d+$/.test(s2) && args.length <= 3) {
          var maxP = $gameScreen.maxPictures();
          var pidN = Math.max(1, Math.min(maxP, parseInt(s0, 10)));
          var tpN = parseInt(s1, 10);
          var trN = Math.max(1, parseInt(s2, 10));
          if (command === 'P_CALL_CE') {
            var maxCe = ($dataCommonEvents ? $dataCommonEvents.length - 1 : 9999);
            tpN = Math.max(1, Math.min(maxCe, tpN));
            $gameScreen.setPictureCallCommon(pidN, tpN, trN, null);
          } else {
            $gameScreen.setPictureCallCommon(pidN, Math.max(1, tpN) * -1, trN, null);
          }
          return;
        }
      } else if (command === 'P_CALL_CE_REMOVE' && args && args.length >= 1 &&
                 typeof $gameScreen !== 'undefined' && $gameScreen && $gameScreen.setPictureRemoveCommon) {
        var r0 = String(args[0] || '');
        if (/^\d+$/.test(r0)) {
          $gameScreen.setPictureRemoveCommon(Math.max(1, Math.min($gameScreen.maxPictures(), parseInt(r0, 10))));
          return;
        }
      } else if ((command === 'EMW_メッセージウィンドウ強制終了' || command === 'EMW_MESSAGEWINDOW_CLOSE') &&
                 args && args.length >= 1 && typeof $gameMessageEx !== 'undefined' && $gameMessageEx) {
        var ew0 = String(args[0] || '');
        if (/^\d+$/.test(ew0)) {
          var wid = parseInt(ew0, 10);
          var wObj = $gameMessageEx.window(wid);
          if (wObj) {
            if (wObj.isBusyBase && wObj.isBusyBase()) wObj.terminate();
          }
          return;
        }
      }
      _GI_pcFastOrig.call(this, command, args);
    };

    // Lazy O(N) stack-scan jump/label + flat Int32Array bytecode compiler for MV event command lists.
    // Pure Switch/Var branches, Else, Jump, NOP, unchanged Switch/Var writes, no-op code 234 tints,
    // and `!$gameScreen.picture(...)` checks run directly in native C++ (`W.fastStepList`).
    var _listMetaMap = new WeakMap();
    var _rxPicConst = /^(!)?\$gameScreen\.picture\(\s*(\d+)\s*\);?$/;
    var _rxPicVar = /^(!)?\$gameScreen\.picture\(\s*\$gameVariables\.value\(\s*(\d+)\s*\)\s*\);?$/;
    function getListMeta(list) {
      var meta = _listMetaMap.get(list);
      if (meta) return meta;
      var n = list.length;
      var skipTo = new Int32Array(n);
      skipTo.fill(-1);
      var loopStart = new Int32Array(n);
      loopStart.fill(-1);
      var labels = Object.create(null);
      var stIdx = [];
      var stInd = [];
      var loopStIdx = [];
      var loopStInd = [];
      for (var i = 0; i < n; i++) {
        var c = list[i];
        if (!c) continue;
        var ind = c.indent | 0;
        while (stInd.length > 0 && ind <= stInd[stInd.length - 1]) {
          skipTo[stIdx.pop()] = i - 1;
          stInd.pop();
        }
        var code = c.code;
        if (code === 112) {
          while (loopStInd.length > 0 && loopStInd[loopStInd.length - 1] >= ind) {
            loopStIdx.pop();
            loopStInd.pop();
          }
          loopStIdx.push(i);
          loopStInd.push(ind);
        } else if (code === 413) {
          while (loopStInd.length > 0 && loopStInd[loopStInd.length - 1] > ind) {
            loopStIdx.pop();
            loopStInd.pop();
          }
          if (loopStInd.length > 0 && loopStInd[loopStInd.length - 1] === ind) {
            loopStart[i] = loopStIdx.pop();
            loopStInd.pop();
          }
        } else {
          while (loopStInd.length > 0 && loopStInd[loopStInd.length - 1] >= ind) {
            loopStIdx.pop();
            loopStInd.pop();
          }
        }
        if (code === 111 || code === 411) {
          stIdx.push(i);
          stInd.push(ind);
        } else if (code === 118 && c.parameters) {
          var lbl = c.parameters[0];
          if (labels[lbl] === undefined) labels[lbl] = i;
        }
      }
      while (stIdx.length > 0) {
        skipTo[stIdx.pop()] = n - 1;
        stInd.pop();
      }
      // Build flat 8-int32-per-command table for W.fastStepList:
      // [op, indent/pid, a, b, c, nextIfFalse/gray, flags, reserved]
      // op: 0=NOP, 1=ELSE, 2=SW, 3=VAR_CONST, 4=VAR_VAR, 5=JMP_YIELD_LEGACY, 6=JMP_YIELD,
      //     7=STOP, 8=SET_SW_NOOP_CHECK, 9=SET_VAR_CONST_NOOP, 10=SET_VAR_VAR_NOOP,
      //     11=TINT_PIC_NOOP_CHECK, 12=HAS_PIC_CONST, 13=HAS_PIC_VAR,
      //     14=LOOP_START (code 112), 15=LOOP_REPEAT (code 413)
      var ops = new Int32Array(n * 8);
      for (var k = 0; k < n; k++) {
        var base = k * 8;
        var cmd = list[k];
        if (!cmd) { ops[base] = 7; continue; }
        var cd = cmd.code;
        var ind2 = cmd.indent | 0;
        var pr = cmd.parameters;
        if (cd === 0 || cd === 108 || cd === 408 || cd === 118 || cd === 412) {
          ops[base] = 0;
          ops[base + 2] = k + 1;
        } else if (cd === 112) {
          ops[base] = 14;
          ops[base + 2] = k + 1;
        } else if (cd === 413) {
          var ls413 = loopStart[k];
          if (ls413 >= 0) {
            ops[base] = 15;
            ops[base + 2] = ls413 + 1;
            ops[base + 3] = ls413;
          } else {
            ops[base] = 7;
          }
        } else if (cd === 411) {
          ops[base] = 1;
          ops[base + 1] = ind2;
          ops[base + 5] = skipTo[k] + 1;
        } else if (cd === 111 && pr) {
          var p0 = pr[0];
          var nextIdx = skipTo[k] + 1;
          var hasElse = (nextIdx < n && list[nextIdx] && list[nextIdx].code === 411 && list[nextIdx].indent === ind2) ? 1 : 0;
          if (p0 === 0 && typeof pr[1] === 'number') {
            ops[base] = 2;
            ops[base + 1] = ind2;
            ops[base + 2] = pr[1] | 0;
            ops[base + 3] = (pr[2] === 0) ? 1 : 0;
            ops[base + 5] = nextIdx;
            ops[base + 6] = hasElse;
          } else if (p0 === 1 && typeof pr[1] === 'number' && typeof pr[3] === 'number' &&
                     (pr[3] | 0) === pr[3]) {
            ops[base] = (pr[2] === 0) ? 3 : 4;
            ops[base + 1] = ind2;
            ops[base + 2] = pr[1] | 0;
            ops[base + 3] = pr[3] | 0;
            ops[base + 4] = pr[4] | 0;
            ops[base + 5] = nextIdx;
            ops[base + 6] = hasElse;
          } else if (p0 === 12 && typeof pr[1] === 'string') {
            var sTrim = pr[1].trim();
            var pm = _rxPicConst.exec(sTrim);
            if (pm) {
              ops[base] = 12;
              ops[base + 1] = ind2;
              ops[base + 2] = parseInt(pm[2], 10) | 0;
              ops[base + 3] = pm[1] ? 0 : 1; // 0 = want absent (!pic), 1 = want present (pic)
              ops[base + 5] = nextIdx;
              ops[base + 6] = hasElse;
            } else {
              var pvm = _rxPicVar.exec(sTrim);
              if (pvm) {
                ops[base] = 13;
                ops[base + 1] = ind2;
                ops[base + 2] = parseInt(pvm[2], 10) | 0;
                ops[base + 3] = pvm[1] ? 0 : 1;
                ops[base + 5] = nextIdx;
                ops[base + 6] = hasElse;
              } else {
                ops[base] = 7;
              }
            }
          } else {
            ops[base] = 7;
          }
        } else if (cd === 119 && pr) {
          var lt = labels[pr[0]];
          if (lt !== undefined) {
            // Exact vanilla rpg_objects.js jumpTo() indent-transition _branch clear bitmask.
            var sIdx = lt < k ? lt : k;
            var eIdx = lt > k ? lt : k;
            var jInd = cmd.indent;
            var cMask = 0;
            var maskOk = true;
            for (var ji = sIdx; ji <= eIdx; ji++) {
              var lc = list[ji];
              if (!lc) { maskOk = false; break; }
              var nInd = lc.indent;
              if (nInd !== jInd) {
                if (typeof jInd !== 'number' || (jInd | 0) !== jInd || jInd < 0 || jInd >= 31) {
                  maskOk = false;
                  break;
                }
                cMask |= (1 << jInd);
                jInd = nInd;
              }
            }
            if (maskOk) {
              ops[base] = 6;
              ops[base + 2] = lt + 1;
              ops[base + 3] = cMask;
            } else {
              ops[base] = 7;
            }
          } else {
            ops[base] = 0;
            ops[base + 2] = k + 1;
          }
        } else if (cd === 121 && pr && typeof pr[0] === 'number' && typeof pr[1] === 'number') {
          ops[base] = 8;
          ops[base + 2] = pr[0] | 0;
          ops[base + 3] = pr[1] | 0;
          ops[base + 4] = (pr[2] === 0) ? 1 : 0;
        } else if (cd === 122 && pr && pr[2] === 0 && (pr[3] === 0 || pr[3] === 1) &&
                   typeof pr[0] === 'number' && typeof pr[1] === 'number' &&
                   typeof pr[4] === 'number' && (pr[4] | 0) === pr[4]) {
          ops[base] = (pr[3] === 0) ? 9 : 10;
          ops[base + 2] = pr[0] | 0;
          ops[base + 3] = pr[1] | 0;
          ops[base + 4] = pr[4] | 0;
        } else if (cd === 234 && pr && !pr[3] && typeof pr[0] === 'number' &&
                   Array.isArray(pr[1]) && pr[1].length >= 4 && (pr[2] | 0) <= 1) {
          ops[base] = 11;
          ops[base + 1] = pr[0] | 0;
          ops[base + 2] = pr[1][0] | 0;
          ops[base + 3] = pr[1][1] | 0;
          ops[base + 4] = pr[1][2] | 0;
          ops[base + 5] = pr[1][3] | 0;
        } else {
          ops[base] = 7;
        }
      }
      // Collapse consecutive NOP runs so chains of 412/0/108/408 jump in a single step.
      for (var m = n - 1; m >= 0; m--) {
        var mb = m * 8;
        if (ops[mb] === 0) {
          var nxt = ops[mb + 2];
          if (nxt < n && ops[nxt * 8] === 0) {
            ops[mb + 2] = ops[nxt * 8 + 2];
          }
        }
      }
      meta = { skipTo: skipTo, loopStart: loopStart, labels: labels, ops: ops };
      _listMetaMap.set(list, meta);
      return meta;
    }

    Game_Interpreter.prototype.skipBranch = function() {
      var list = this._list;
      if (!list) return;
      var meta = getListMeta(list);
      var target = meta.skipTo[this._index];
      if (target >= this._index) {
        this._index = target;
      } else {
        while (this._index + 1 < list.length && list[this._index + 1].indent > this._indent) {
          this._index++;
        }
      }
    };

    Game_Interpreter.prototype.command413 = function() {
      var list = this._list;
      if (list) {
        var ls = getListMeta(list).loopStart[this._index];
        if (ls >= 0) {
          this._index = ls;
          return true;
        }
      }
      do {
        this._index--;
      } while (this._index > 0 && this.currentCommand() && this.currentCommand().indent !== this._indent);
      return true;
    };

    Game_Interpreter.prototype.command119 = function() {
      var list = this._list;
      if (!list) return true;
      var target = getListMeta(list).labels[this._params[0]];
      if (target !== undefined) {
        this.jumpTo(target);
        return false;
      }
      return true;
    };

    var _childPoolMap = new WeakMap();
    var _winterBaseUpdateChild = Game_Interpreter.prototype.updateChild;
    Game_Interpreter.prototype.update = function() {
      var list = this._list;
      if (!list) return;
      while (list) {
        if (this._callingSelectedEvent || this.updateChild !== _winterBaseUpdateChild) {
          if (this.updateChild()) break;
        } else if (this._childInterpreter) {
          this._childInterpreter.update();
          if (this._childInterpreter._list) break;
          this._childInterpreter = null;
        }
        if (this._waitCount > 0) {
          this._waitCount--;
          break;
        }
        if (this._waitMode) {
          if (this.updateWaitMode()) break;
        }
        if (SceneManager._exiting || SceneManager._nextScene) break;

        var swData = $gameSwitches ? $gameSwitches._data : null;
        var varData = $gameVariables ? $gameVariables._data : null;
        var meta = getListMeta(list);
        var skipTo = meta.skipTo;
        var ops = meta.ops;
        var len = list.length;
        var idx = this._index;
        var fc = Graphics.frameCount;
        if (this._frameCount !== fc) {
          this._frameCount = fc;
          this._freezeChecker = 0;
        }
        var freeze = this._freezeChecker;
        var yielded = false;
        var swLim = ($dataSystem && $dataSystem.switches) ? $dataSystem.switches.length : 0;
        var varLim = ($dataSystem && $dataSystem.variables) ? $dataSystem.variables.length : 0;
        var basePicsArr = (typeof $gameScreen !== 'undefined' && $gameScreen && $gameScreen._pictures &&
                           (!$gameSystem || !$gameSystem.pictureNumVariable) &&
                           (typeof $gameParty === 'undefined' || !$gameParty || !$gameParty.inBattle()))
          ? $gameScreen._pictures : null;

        while (idx < len) {
          if (swData && varData && ops && ops[idx << 3] !== 7) {
            var picsArr = (basePicsArr && !$gameScreen._pictureTargetAll) ? basePicsArr : null;
            var nextPos = W.fastStepList(ops, idx, len, swData, varData, this._branch, swLim, varLim, picsArr);
            if (nextPos < 0) {
              // code 119 jump -> yield 1 frame at decoded target index (vanilla MV 1.6.1)
              idx = -(nextPos + 1);
              this._index = idx;
              yielded = true;
              break;
            }
            if (nextPos >= len) {
              idx = nextPos;
              break;
            }
            idx = nextPos;
          }
          var cmd = list[idx];
          if (!cmd) {
            this._index = idx;
            this.terminate();
            list = null;
            yielded = true;
            break;
          }
          var code = cmd.code;
          if (code === 0 || code === 108 || code === 408 || code === 118 || code === 412) {
            idx++;
            if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
            continue;
          }
          if (code === 411) {
            // Reached Else after true branch -> skip Else body in O(1)
            if (this._branch[cmd.indent] !== false) {
              idx = skipTo[idx] + 1;
            } else {
              idx++;
            }
            if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
            continue;
          }
          var p = cmd.parameters;
          if (code === 111) {
            var p0 = p[0];
            if (p0 === 0 && swData) {
              var bres = (!!swData[p[1]]) === (p[2] === 0);
              this._branch[cmd.indent] = bres;
              idx = bres ? (idx + 1) : (skipTo[idx] + 1);
              if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
              continue;
            }
            if (p0 === 1 && varData) {
              var v1 = varData[p[1]] || 0;
              var v2 = (p[2] === 0) ? p[3] : (varData[p[3]] || 0);
              var op = p[4];
              var vres = (op === 0) ? (v1 === v2)
                       : (op === 1) ? (v1 >= v2)
                       : (op === 2) ? (v1 <= v2)
                       : (op === 3) ? (v1 > v2)
                       : (op === 4) ? (v1 < v2)
                       : (v1 !== v2);
              this._branch[cmd.indent] = vres;
              idx = vres ? (idx + 1) : (skipTo[idx] + 1);
              if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
              continue;
            }
            if (p0 === 2 && this._eventId > 0 && $gameSelfSwitches) {
              var skey = [this._mapId, this._eventId, p[1]];
              var ssres = ($gameSelfSwitches.value(skey) === (p[2] === 0));
              this._branch[cmd.indent] = ssres;
              idx = ssres ? (idx + 1) : (skipTo[idx] + 1);
              if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
              continue;
            }
            if (p0 === 4 && $gameActors) {
              var act = $gameActors.actor(p[1]);
              var ares = false;
              if (act) {
                var ak = p[2];
                if (ak === 3) ares = act.hasSkill(p[3]);
                else if (ak === 6) ares = act.isStateAffected(p[3]);
                else if (ak === 0) ares = $gameParty.members().indexOf(act) >= 0;
                else if (ak === 1) ares = (act.name() === p[3]);
                else if (ak === 2) ares = act.isClass($dataClasses[p[3]]);
                else if (ak === 4) ares = act.hasWeapon($dataWeapons[p[3]]);
                else if (ak === 5) ares = act.hasArmor($dataArmors[p[3]]);
              }
              this._branch[cmd.indent] = ares;
              idx = ares ? (idx + 1) : (skipTo[idx] + 1);
              if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
              continue;
            }
            if (p0 === 12) {
              var rawCond = p[1];
              var fastCond = kFastCond111[rawCond];
              var cfn = fastCond || getCompiledExprFn(rawCond);
              if (cfn) {
                if (!fastCond) {
                  this._index = idx;
                  this._indent = cmd.indent;
                  this._params = p;
                }
                var sres = false;
                try {
                  sres = !!cfn.call(this);
                } catch (ce) {
                  sres = false;
                  if (typeof Yanfly !== 'undefined' && Yanfly.Util && Yanfly.Util.displayError) {
                    Yanfly.Util.displayError(ce, rawCond, 'CONDITIONAL BRANCH SCRIPT ERROR');
                  }
                }
                this._branch[cmd.indent] = sres;
                idx = sres ? (idx + 1) : (skipTo[idx] + 1);
                if (!fastCond) {
                  swData = $gameSwitches ? $gameSwitches._data : null;
                  varData = $gameVariables ? $gameVariables._data : null;
                  if (this._list !== list) {
                    list = this._list;
                    idx = this._index;
                    if (!list) yielded = true;
                    break;
                  }
                  if (this._childInterpreter || this._waitCount > 0 || this._waitMode ||
                      SceneManager._exiting || SceneManager._nextScene) {
                    this._index = idx;
                    break;
                  }
                }
                if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
                continue;
              }
            }
          } else if (code === 117 && $dataCommonEvents) {
            var ceId117 = p[0] | 0;
            var ce117 = $dataCommonEvents[ceId117];
            idx++;
            if (ce117 && ce117.list) {
              var evId117 = this.isOnCurrentMap() ? this._eventId : 0;
              var child = _childPoolMap.get(this);
              if (!child || child._depth !== this._depth + 1) {
                child = new Game_Interpreter(this._depth + 1);
                _childPoolMap.set(this, child);
              } else {
                if (child._depth >= 100 && child.checkOverflow) {
                  child.checkOverflow();
                }
                child._branch = {};
                child._freezeChecker = 0;
                child._frameCount = 0;
                child._windowId = 0;
                child._paSoundFrame = 0;
                child._callingSelectedEvent = false;
                child._setupFromPicture = false;
                child._indent = 0;
                child._params = null;
                setWinterCeId(child, 0);
              }
              child.setup(ce117.list, evId117);
              setWinterCeId(child, ceId117);
              this._childInterpreter = child;
              this._index = idx;
              child.update();
              swData = $gameSwitches ? $gameSwitches._data : null;
              varData = $gameVariables ? $gameVariables._data : null;
              if (this._list !== list) {
                list = this._list;
                idx = this._index;
                if (!list) yielded = true;
                break;
              }
              if (child._list) {
                yielded = true;
                break;
              }
              if (this._childInterpreter === child) {
                this._childInterpreter = null;
              }
              if (this._childInterpreter || this._waitCount > 0 || this._waitMode ||
                  SceneManager._exiting || SceneManager._nextScene) {
                break;
              }
            }
            if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
            continue;
          } else if (code === 119) {
            var lTarget = meta.labels[p[0]];
            if (lTarget !== undefined) {
              this._index = idx;
              this._indent = cmd.indent;
              this.jumpTo(lTarget);
              this._index++;
              yielded = true;
              break;
            } else {
              idx++;
            }
            if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
            continue;
          } else if (code === 121 && $gameSwitches) {
            var sv = (p[2] === 0);
            for (var si = p[0], se = p[1]; si <= se; si++) {
              $gameSwitches.setValue(si, sv);
            }
            idx++;
            if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
            continue;
          } else if (code === 122 && $gameVariables && (p[3] === 0 || p[3] === 1 || p[3] === 4)) {
            var val122 = 0;
            var ok122 = true;
            var fastOp = null;
            if (p[3] === 0) {
              val122 = p[4];
            } else if (p[3] === 1) {
              val122 = varData ? (varData[p[4]] || 0) : $gameVariables.value(p[4]);
            } else {
              var rawOp = p[4];
              fastOp = kFastOp122[rawOp];
              var ofn = fastOp || getCompiledExprFn(rawOp);
              if (ofn) {
                if (!fastOp) {
                  this._index = idx;
                  this._indent = cmd.indent;
                  this._params = p;
                }
                try {
                  val122 = ofn.call(this);
                } catch (oe) {
                  val122 = 0;
                  if (typeof Yanfly !== 'undefined' && Yanfly.Util && Yanfly.Util.displayError) {
                    Yanfly.Util.displayError(oe, rawOp, 'CONTROL VARIABLE SCRIPT ERROR');
                  }
                }
                if (!fastOp) {
                  swData = $gameSwitches ? $gameSwitches._data : null;
                  varData = $gameVariables ? $gameVariables._data : null;
                }
              } else {
                ok122 = false;
              }
            }
            if (ok122) {
              var vop = p[2];
              for (var vi = p[0], ve = p[1]; vi <= ve; vi++) {
                if (vop === 0) {
                  $gameVariables.setValue(vi, val122);
                } else {
                  this.operateVariable(vi, vop, val122);
                }
              }
              idx++;
              if (p[3] === 4 && !fastOp) {
                if (this._list !== list) {
                  list = this._list;
                  idx = this._index;
                  if (!list) yielded = true;
                  break;
                }
                if (this._childInterpreter || this._waitCount > 0 || this._waitMode ||
                    SceneManager._exiting || SceneManager._nextScene) {
                  this._index = idx;
                  break;
                }
              }
              if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
              continue;
            }
          } else if (code === 231 && $gameSystem && !$gameSystem.pictureNumVariable && $gameScreen) {
            var x231, y231;
            if (p[3] === 0) {
              x231 = p[4]; y231 = p[5];
            } else {
              x231 = varData ? (varData[p[4]] || 0) : $gameVariables.value(p[4]);
              y231 = varData ? (varData[p[5]] || 0) : $gameVariables.value(p[5]);
            }
            $gameScreen.showPicture(p[0], p[1], p[2], x231, y231, p[6], p[7], p[8], p[9]);
            idx++;
            if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
            continue;
          } else if (code === 232 && !p[11] && $gameSystem && !$gameSystem.pictureNumVariable && $gameScreen) {
            var x232, y232;
            if (p[3] === 0) {
              x232 = p[4]; y232 = p[5];
            } else {
              x232 = varData ? (varData[p[4]] || 0) : $gameVariables.value(p[4]);
              y232 = varData ? (varData[p[5]] || 0) : $gameVariables.value(p[5]);
            }
            $gameScreen.movePicture(p[0], p[2], x232, y232, p[6], p[7], p[8], p[9], p[10]);
            idx++;
            if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
            continue;
          } else if (code === 234 && !p[3] && $gameSystem && !$gameSystem.pictureNumVariable &&
                     $gameScreen && !$gameScreen._pictureTargetAll) {
            var tpic = $gameScreen.picture(p[0]);
            if (!tpic) {
              idx++;
              if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
              continue;
            }
            var nt = p[1];
            var tdur = p[2];
            var ct = tpic._tone;
            if (tdur <= 1 && tpic._toneDuration === 0 && ct && nt &&
                ct[0] === nt[0] && ct[1] === nt[1] && ct[2] === nt[2] && ct[3] === nt[3]) {
              idx++;
              if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
              continue;
            }
            tpic.tint(nt, tdur);
            idx++;
            if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
            continue;
          } else if (code === 235 && $gameSystem && !$gameSystem.pictureNumVariable &&
                     $gameScreen && !$gameScreen._pictureTargetAll) {
            var rid235 = $gameScreen.realPictureId(p[0]);
            if ($gameScreen._pictures[rid235]) {
              $gameScreen.erasePicture(p[0]);
            }
            idx++;
            if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
            continue;
          } else if (code === 356) {
            var pcArgs = p[0].split(' ');
            var pcCmd = pcArgs.shift();
            this._index = idx;
            this._params = p;
            this._indent = cmd.indent;
            this.pluginCommand(pcCmd, pcArgs);
            swData = $gameSwitches ? $gameSwitches._data : null;
            varData = $gameVariables ? $gameVariables._data : null;
            if (this._list !== list) {
              list = this._list;
              idx = this._index;
              if (!list) yielded = true;
              break;
            }
            idx = this._index + 1;
            if (this._childInterpreter || this._waitCount > 0 || this._waitMode ||
                SceneManager._exiting || SceneManager._nextScene) {
              this._index = idx;
              break;
            }
            if (++freeze >= 100000) { this._index = idx; yielded = true; break; }
            continue;
          }

          // Fallback to standard MV executeCommand for all other command codes
          this._index = idx;
          this._freezeChecker = freeze;
          if (!this.executeCommand()) {
            yielded = true;
            break;
          }
          idx = this._index;
          freeze = this._freezeChecker + 1;
          swData = $gameSwitches ? $gameSwitches._data : null;
          varData = $gameVariables ? $gameVariables._data : null;
          if (this._list !== list) {
            list = this._list;
            if (!list) yielded = true;
            break;
          }
          if (this._childInterpreter || this._waitCount > 0 || this._waitMode ||
              SceneManager._exiting || SceneManager._nextScene) {
            break;
          }
          if (freeze >= 100000) { yielded = true; break; }
        }
        this._freezeChecker = freeze;
        if (yielded) break;
        if (list && idx >= list.length) {
          this._index = idx;
          if (!this._childInterpreter && this._waitCount <= 0 && !this._waitMode &&
              !SceneManager._exiting && !SceneManager._nextScene) {
            this.terminate();
            break;
          }
        } else {
          this._index = idx;
        }
        list = this._list;
      }
    };
    Game_Interpreter.prototype._winterFastEvalHooked = true;
  }

  // Stamp non-enumerable `_winterCeId` on Common Event interpreters (0 on clear) for zero-alloc
  // telemetry walk in C++ `query_ui_input_state()`.
  if (G.__winterPluginsLoaded && typeof Game_Interpreter !== 'undefined') {
    if (Game_Interpreter.prototype.clear && !Game_Interpreter.prototype._winterCeIdClearHooked) {
      var _GI_clear_ceId = Game_Interpreter.prototype.clear;
      Game_Interpreter.prototype.clear = function() {
        _GI_clear_ceId.call(this);
        setWinterCeId(this, 0);
      };
      Game_Interpreter.prototype._winterCeIdClearHooked = true;
    }
    if (Game_Interpreter.prototype.command117 && !Game_Interpreter.prototype._winterCmd117Hooked) {
      var _GI_cmd117_ceId = Game_Interpreter.prototype.command117;
      Game_Interpreter.prototype.command117 = function() {
        var ceId = (this._params && this._params[0]) ? (this._params[0] | 0) : 0;
        var r = _GI_cmd117_ceId.apply(this, arguments);
        if (this._childInterpreter && ceId > 0) {
          setWinterCeId(this._childInterpreter, ceId);
        }
        return r;
      };
      Game_Interpreter.prototype._winterCmd117Hooked = true;
    }
    if (Game_Interpreter.prototype.setupReservedCommonEvent &&
        !Game_Interpreter.prototype._winterReservedCeHooked) {
      var _GI_setupResCe = Game_Interpreter.prototype.setupReservedCommonEvent;
      Game_Interpreter.prototype.setupReservedCommonEvent = function() {
        var ceObj = (typeof $gameTemp !== 'undefined' && $gameTemp &&
                     $gameTemp.isCommonEventReserved && $gameTemp.isCommonEventReserved() &&
                     $gameTemp.reservedCommonEvent)
          ? $gameTemp.reservedCommonEvent() : null;
        var ceId = ceObj ? (ceObj.id | 0) : 0;
        var ok = _GI_setupResCe.apply(this, arguments);
        if (ok && ceId > 0) setWinterCeId(this, ceId);
        return ok;
      };
      Game_Interpreter.prototype._winterReservedCeHooked = true;
    }
  }

  // 14. Replace Winter Memories' disabled recursive Game_Interpreter.requestImages with a strictly
  //     bounded, non-recursive depth-0 Core 1 async prefetch (zero CE recursion, zero JS Bitmap allocs).
  //     Scans code 231 (Show Picture), code 101 (Face), and Nupu_AnimeSetter code 355/655 "pictures/..."
  //     literals (e.g. Tachi_Miyuki portraits) directly into Core 1 MvImageDecodeWorker!
  if (G.__winterPluginsLoaded && typeof Game_Interpreter !== 'undefined' &&
      Game_Interpreter.prototype.setup && !Game_Interpreter.prototype._winterReqDedupHooked) {
    var _reqMapId = -1;
    var _reqLists = new WeakSet();
    var _nupuPicRx = /["'](pictures\/[^"'\\]+)["']/g;
    function _prefetchTopLevelEventList(list) {
      if (!list || !list.length) return;
      var scanLim = Math.min(list.length, 180);
      var queued = 0;
      var seen = Object.create(null);
      function q(rel) {
        if (queued >= 24 || !rel || seen[rel]) return;
        seen[rel] = true;
        if (W.vfsImageExists(rel)) {
          W.imagePrefetch(rel);
          queued++;
        }
      }
      for (var i = 0; i < scanLim && queued < 24; i++) {
        var c = list[i];
        if (!c || !c.parameters) continue;
        var code = c.code;
        if (code === 231) {
          var pn = c.parameters[1];
          if (pn) q(resolvePicturePath(pn));
        } else if (code === 101) {
          var fn = c.parameters[0];
          if (fn) q('img/faces/' + fn + '.png');
        } else if (code === 355 || code === 655) {
          var s = c.parameters[0];
          if (typeof s === 'string' && s.indexOf('pictures/') >= 0) {
            _nupuPicRx.lastIndex = 0;
            var m;
            while ((m = _nupuPicRx.exec(s)) !== null && queued < 24) {
              q('img/' + m[1] + '.png');
            }
          }
        }
      }
    }
    if (typeof Game_Map !== 'undefined' && Game_Map.prototype.setup) {
      var _GM_setup_req = Game_Map.prototype.setup;
      Game_Map.prototype.setup = function(mapId) {
        _reqMapId = -1;
        return _GM_setup_req.apply(this, arguments);
      };
    }
    Game_Interpreter.prototype.setup = function(list, eventId) {
      this.clear();
      var mapId = (typeof $gameMap !== 'undefined' && $gameMap && $gameMap.mapId) ? $gameMap.mapId() : 0;
      this._mapId = mapId;
      this._eventId = eventId || 0;
      this._list = list;
      if (mapId !== _reqMapId) {
        _reqMapId = mapId;
        _reqLists = new WeakSet();
      }
      // Only prefetch top-level (depth === 0) lists; NEVER recursively traverse code 117 Common Events!
      if (this._depth === 0 && list && !_reqLists.has(list)) {
        _reqLists.add(list);
        _prefetchTopLevelEventList(list);
      }
    };
    Game_Interpreter.prototype._winterReqDedupHooked = true;
  }

  // 15. Route RequestQueue background prefetch directly to Core 1 MvImageDecodeWorker via W.imagePrefetch.
  if (G.__winterPluginsLoaded && typeof Bitmap !== 'undefined' &&
      Bitmap.prototype.startRequest && !Bitmap.prototype._winterAsyncReqHooked) {
    var _B_startRequest = Bitmap.prototype.startRequest;
    Bitmap.prototype.startRequest = function() {
      if (this._loadingState === 'pending') {
        var u = this._url;
        if (u && u.indexOf('data:') !== 0) {
          this._decodeAfterRequest = false;
          W.imagePrefetch(u);
          this._loadingState = 'purged';
          return;
        }
      }
      var prev = !!G.__winterAsyncImgNext;
      G.__winterAsyncImgNext = true;
      try {
        return _B_startRequest.apply(this, arguments);
      } finally {
        G.__winterAsyncImgNext = prev;
      }
    };
    if (typeof RequestQueue !== 'undefined' && RequestQueue.prototype.update) {
      var _RQ_update = RequestQueue.prototype.update;
      RequestQueue.prototype.update = function() {
        for (var k = 0; k < 8 && this._queue.length > 0; k++) {
          var before = this._queue.length;
          _RQ_update.call(this);
          if (this._queue.length >= before) break;
        }
      };
    }
    Bitmap.prototype._winterAsyncReqHooked = true;
  }

  // 16. Track Sprite._hasToneOrBlend so MvSceneExtractor skips tone/blend array reads on untoned sprites.
  if (typeof Sprite !== 'undefined' && Sprite.prototype.setColorTone && !Sprite.prototype._winterToneTrackHooked) {
    var _S_init_tone = Sprite.prototype.initialize;
    var _S_setColorTone = Sprite.prototype.setColorTone;
    var _S_setBlendColor = Sprite.prototype.setBlendColor;
    function _syncHasToneOrBlend(sp) {
      var t = sp._colorTone;
      var b = sp._blendColor;
      sp._hasToneOrBlend = !!(
        (t && (t[0] || t[1] || t[2] || t[3])) ||
        (b && b[3])
      );
    }
    Sprite.prototype.initialize = function() {
      _S_init_tone.apply(this, arguments);
      _syncHasToneOrBlend(this);
    };
    Sprite.prototype.setColorTone = function(tone) {
      _S_setColorTone.call(this, tone);
      _syncHasToneOrBlend(this);
    };
    Sprite.prototype.setBlendColor = function(color) {
      _S_setBlendColor.call(this, color);
      _syncHasToneOrBlend(this);
    };
    Sprite.prototype._winterToneTrackHooked = true;
  }

  // 17. Zero-closure update loops (WindowLayer, Scene_Base, Sprite, Tilemap, Game_Map),
  //     closed FTKR_ExMessageWindow2 50-window culling, cached Game_Map.events(), pre-filtered
  //     autorun CEs, per-map Switch/Var dependency-indexed refresh, Chronus addTime(0) guard,
  //     and MOG_Weather_EX hoisted particle update loop.
  if (G.__winterPluginsLoaded && typeof WindowLayer !== 'undefined' && !WindowLayer.prototype._winterCullUpdateHooked) {
    WindowLayer.prototype.update = function() {
      var chs = this.children;
      var msgBusyScroll = (typeof $gameMessage !== 'undefined' && $gameMessage && $gameMessage._scrollMode);
      for (var i = 0, n = chs.length; i < n; i++) {
        var ch = chs[i];
        if (!ch || !ch.update) continue;
        if (ch._isWindow) {
          if (ch._openness <= 0 && !ch._opening && !ch._closing) {
            if (ch.startMessage) {
              // Window_Message / Window_MessageEx (always has active=true even when closed!):
              // skip unless its bound Game_Message has pending work or active display/terminate state.
              var gm = ch._gameMessage;
              if (!gm || (!ch._textState && !ch._waitCount && !ch.pause &&
                  !gm._finishDisp && !gm._terminate &&
                  (!gm._texts || gm._texts.length === 0) &&
                  (!gm._choices || gm._choices.length === 0) &&
                  !gm._numInputVariableId && !gm._itemChoiceVariableId)) {
                continue;
              }
            } else if (ch._index === undefined || !ch.active) {
              // Non-selectable display windows (Window_Gold, etc. always have active=true) or
              // inactive Window_Selectable sub-windows (ChoiceList/NumberInput/EventItem) -> cull!
              continue;
            }
          } else if (!ch.visible && ch._allTextHeight !== undefined && !msgBusyScroll && !ch._text) {
            // Hidden idle Window_ScrollText
            continue;
          }
        }
        ch.update();
      }
    };
    if (typeof Scene_Base !== 'undefined' && Scene_Base.prototype.updateChildren) {
      Scene_Base.prototype.updateChildren = function() {
        var chs = this.children;
        for (var i = 0, n = chs.length; i < n; i++) {
          var ch = chs[i];
          if (ch && ch.update) ch.update();
        }
      };
    }
    // Compact active-picture tracking (WeakMap on Game_Screen -> ZERO own properties in .rpgsave!)
    // Cuts updatePictures, _animSnaps, _pictureContainer.update/updateTransform, updateTouchPictures,
    // and query_ui_input_state from 101 slots down to ~16 active pictures!
    var _gsActivePicsMap = new WeakMap();
    function _getGsPicState(gs) {
      var st = _gsActivePicsMap.get(gs);
      if (!st) {
        st = { rids: [], gen: 1, dirty: true };
        _gsActivePicsMap.set(gs, st);
      }
      return st;
    }
    function _markGsPicsDirty(gs) {
      if (!gs) return;
      var st = _getGsPicState(gs);
      st.dirty = true;
      st.gen = (st.gen + 1) | 0;
    }
    function _getActivePicRids(gs) {
      if (!gs || !gs._pictures) return [];
      var st = _getGsPicState(gs);
      if (st.dirty) {
        var pics = gs._pictures;
        var out = [];
        for (var i = 1, n = pics.length; i < n; i++) {
          if (pics[i]) out.push(i);
        }
        st.rids = out;
        st.dirty = false;
      }
      return st.rids;
    }
    function _syncPictureContainerActive(spriteset) {
      if (!spriteset || !spriteset._pictureContainer) return;
      var pcont = spriteset._pictureContainer;
      if (pcont._winterZDirty && G._winterFlushPictureZSort) {
        G._winterFlushPictureZSort(spriteset);
        pcont._winterPicGen = -1;
      }
      var gs = (typeof $gameScreen !== 'undefined') ? $gameScreen : null;
      var pics = (gs && gs._pictures) ? gs._pictures : null;
      if (!pics) return;
      var st = _getGsPicState(gs);
      var inB = !!(typeof $gameParty !== 'undefined' && $gameParty && $gameParty.inBattle());
      var chs = pcont.children;
      var n = chs.length;
      if (pcont._winterActiveCh && pcont._winterPicGen === st.gen &&
          pcont._winterPicBattle === inB && pcont._winterPicLen === n) {
        return;
      }
      var pOff = inB ? gs.maxPictures() : 0;
      var act = [];
      for (var i = 0; i < n; i++) {
        var sp = chs[i];
        if (!sp) continue;
        var pid = sp._pictureId;
        if (pid > 0) {
          if (pics[pid + pOff] || sp.visible || sp._pictureName || sp._bitmap ||
              sp._frameWindow || sp._isDragging || sp._wasOnMouse || sp._holding) {
            act.push(sp);
          }
        } else {
          act.push(sp);
        }
      }
      pcont._winterActiveCh = act;
      pcont._winterPicGen = st.gen;
      pcont._winterPicBattle = inB;
      pcont._winterPicLen = n;
    }
    G._winterSyncPictureContainerActive = _syncPictureContainerActive;
    if (typeof Game_Screen !== 'undefined') {
      if (Game_Screen.prototype.clearPictures) {
        var _GS_clearPics_act = Game_Screen.prototype.clearPictures;
        Game_Screen.prototype.clearPictures = function() {
          _GS_clearPics_act.call(this);
          _markGsPicsDirty(this);
        };
      }
      if (Game_Screen.prototype.showPicture) {
        var _GS_showPic_act = Game_Screen.prototype.showPicture;
        Game_Screen.prototype.showPicture = function(pictureId) {
          var rid = this.realPictureId ? this.realPictureId(pictureId) : pictureId;
          var had = !!(this._pictures && this._pictures[rid]);
          var r = _GS_showPic_act.apply(this, arguments);
          if (!had && this._pictures && this._pictures[rid]) _markGsPicsDirty(this);
          return r;
        };
      }
      if (Game_Screen.prototype.erasePicture) {
        var _GS_erasePic_act = Game_Screen.prototype.erasePicture;
        Game_Screen.prototype.erasePicture = function(pictureId) {
          var all = !!this._pictureTargetAll;
          var rid = this.realPictureId ? this.realPictureId(pictureId) : pictureId;
          var had = all || !!(this._pictures && this._pictures[rid]);
          var r = _GS_erasePic_act.apply(this, arguments);
          if (had) _markGsPicsDirty(this);
          return r;
        };
      }
    }
    if (typeof Spriteset_Base !== 'undefined' && Spriteset_Base.prototype.update) {
      var _SSB_upd_pzi = Spriteset_Base.prototype.update;
      Spriteset_Base.prototype.update = function() {
        _syncPictureContainerActive(this);
        _SSB_upd_pzi.call(this);
        if (G._winterFlushPictureZSort) G._winterFlushPictureZSort(this);
        _syncPictureContainerActive(this);
      };
    }
    if (typeof Sprite !== 'undefined' && Sprite.prototype.update) {
      Sprite.prototype.update = function() {
        var chs = this._winterActiveCh || this.children;
        var n = chs.length;
        if (n === 0) return;
        for (var i = 0; i < n; i++) {
          var ch = chs[i];
          if (ch && ch.update) ch.update();
        }
      };
    }
    if (typeof Sprite_Picture !== 'undefined' && Sprite_Picture.prototype.updateTouch) {
      var _SP_updTouch = Sprite_Picture.prototype.updateTouch;
      Sprite_Picture.prototype.updateTouch = function() {
        var gs = (typeof $gameScreen !== 'undefined') ? $gameScreen : null;
        if (gs) {
          var rid = gs.realPictureId(this._pictureId);
          var cid = gs._pictureCidArray ? gs._pictureCidArray[rid] : null;
          var needMouse = !!(this._wasOnMouse || (cid && (cid[4] || cid[5])));
          var sid = gs._pictureSidArray ? gs._pictureSidArray[rid] : 0;
          var pid = gs._picturePidArray ? gs._picturePidArray[rid] : 0;
          if (!needMouse && !(sid > 0 && TouchInput.isPressed()) && !(pid > 0)) {
            return;
          }
        }
        _SP_updTouch.call(this);
      };
    }
    if (typeof Game_Screen !== 'undefined' && Game_Screen.prototype.updatePictures) {
      Game_Screen.prototype.updatePictures = function() {
        var pics = this._pictures;
        var rids = _getActivePicRids(this);
        for (var i = 0, n = rids.length; i < n; i++) {
          var p = pics[rids[i]];
          if (p) p.update();
        }
        if (typeof $gameVariables !== 'undefined' && $gameVariables && $gameVariables.clearChangedVariables) {
          $gameVariables.clearChangedVariables();
        }
      };
    }
    // Character visual generation counter so Tilemap caches its ~4 active children out of 229!
    // Value-change guarded so Game_Follower.update -> setTransparent() every frame never busts cache!
    G._winterCharVisGen = 1;
    function _bumpCharVisGen() { G._winterCharVisGen = (G._winterCharVisGen + 1) | 0; }
    if (typeof Game_CharacterBase !== 'undefined') {
      if (Game_CharacterBase.prototype.setImage) {
        var _GCB_setImg = Game_CharacterBase.prototype.setImage;
        Game_CharacterBase.prototype.setImage = function(name, idx) {
          if (this._tileId === 0 && this._characterName === name && this._characterIndex === idx) return;
          _bumpCharVisGen();
          return _GCB_setImg.call(this, name, idx);
        };
      }
      if (Game_CharacterBase.prototype.setTileImage) {
        var _GCB_setTile = Game_CharacterBase.prototype.setTileImage;
        Game_CharacterBase.prototype.setTileImage = function(tileId) {
          if (this._tileId === tileId && this._characterName === '') return;
          _bumpCharVisGen();
          return _GCB_setTile.call(this, tileId);
        };
      }
      if (Game_CharacterBase.prototype.setTransparent) {
        var _GCB_setTrans = Game_CharacterBase.prototype.setTransparent;
        Game_CharacterBase.prototype.setTransparent = function(transparent) {
          if (this._transparent === transparent) return;
          _bumpCharVisGen();
          return _GCB_setTrans.call(this, transparent);
        };
      }
      var _chHookNames = ['requestAnimation', 'requestBalloon', 'startDamagePopup'];
      for (var _ci = 0; _ci < _chHookNames.length; _ci++) {
        (function(fnName) {
          if (typeof Game_CharacterBase.prototype[fnName] === 'function') {
            var _orig = Game_CharacterBase.prototype[fnName];
            Game_CharacterBase.prototype[fnName] = function() {
              _bumpCharVisGen();
              return _orig.apply(this, arguments);
            };
          }
        })(_chHookNames[_ci]);
      }
    }
    if (typeof Game_Event !== 'undefined') {
      if (Game_Event.prototype.setupPageSettings) {
        var _GE_setupPg_vis = Game_Event.prototype.setupPageSettings;
        Game_Event.prototype.setupPageSettings = function() {
          _bumpCharVisGen();
          return _GE_setupPg_vis.apply(this, arguments);
        };
      }
      if (Game_Event.prototype.erase) {
        var _GE_erase_vis = Game_Event.prototype.erase;
        Game_Event.prototype.erase = function() {
          _bumpCharVisGen();
          return _GE_erase_vis.apply(this, arguments);
        };
      }
    }
    if (typeof Tilemap !== 'undefined' && Tilemap.prototype.update) {
      Tilemap.prototype.update = function() {
        this.animationCount++;
        this.animationFrame = (this.animationCount / 30) | 0;
        var chs = this.children;
        var n = chs.length;
        var visGen = G._winterCharVisGen;
        var dx = (typeof $gameMap !== 'undefined' && $gameMap) ? $gameMap._displayX : 0;
        var dy = (typeof $gameMap !== 'undefined' && $gameMap) ? $gameMap._displayY : 0;
        var act = this._winterActiveCh;
        if (!act || this._winterActLen !== n || this._winterActGen !== visGen ||
            this._winterActDx !== dx || this._winterActDy !== dy) {
          var curTsId = (typeof $gameMap !== 'undefined' && $gameMap && $gameMap.tilesetId)
            ? $gameMap.tilesetId() : 0;
          act = [];
          var anyPendingFrame1 = false;
          for (var i = 0; i < n; i++) {
            var ch = chs[i];
            if (!ch) continue;
            var c = ch._character;
            if (c) {
              var readyF1 = (ch._tilesetId === curTsId);
              if (!readyF1) {
                anyPendingFrame1 = true;
                act.push(ch);
              } else {
                var isBlank = (!c._characterName && !c._tileId && ch._characterName === '' && !ch._tileId);
                var isTrans = (c._transparent || (c.isTransparent && c.isTransparent()));
                var hasFx = !!(c._animationId || c._balloonId || c._damagePopup ||
                               ch._balloonSprite || ch._popupFlash ||
                               (ch._damages && ch._damages.length) ||
                               (ch._animationSprites && ch._animationSprites.length));
                if ((isBlank || isTrans) && !hasFx) {
                  ch.visible = false;
                } else {
                  act.push(ch);
                }
              }
            } else {
              act.push(ch);
            }
          }
          this._winterActiveCh = act;
          this._winterActLen = n;
          this._winterActGen = anyPendingFrame1 ? -1 : visGen;
          this._winterActDx = dx;
          this._winterActDy = dy;
          this._winterSortDirty = true;
        }
        for (var ai = 0, an = act.length; ai < an; ai++) {
          var ac = act[ai];
          if (ac && ac.update) ac.update();
        }
        var bmps = this.bitmaps;
        for (var j = 0, m = bmps.length; j < m; j++) {
          if (bmps[j]) bmps[j].touch();
        }
      };
      Tilemap.prototype._sortChildren = function() {
        var chs = this.children;
        var n = chs.length;
        if (n <= 1) return;
        var act = this._winterActiveCh;
        if (act && !this._winterSortDirty && this._winterSortLen === n) {
          var moved = false;
          var prevY = this._winterSortY;
          var prevZ = this._winterSortZ;
          if (!prevY || prevY.length !== act.length) {
            moved = true;
          } else {
            for (var k = 0, an = act.length; k < an; k++) {
              if (act[k].y !== prevY[k] || act[k].z !== prevZ[k]) {
                moved = true;
                break;
              }
            }
          }
          if (!moved) return;
        }
        this._winterSortDirty = false;
        this._winterSortLen = n;
        if (act) {
          var sy = this._winterSortY;
          var sz = this._winterSortZ;
          if (!sy || sy.length !== act.length) {
            sy = this._winterSortY = new Array(act.length);
            sz = this._winterSortZ = new Array(act.length);
          }
          for (var s = 0, sn = act.length; s < sn; s++) {
            sy[s] = act[s].y;
            sz[s] = act[s].z;
          }
        }
        for (var i = 1; i < n; i++) {
          var a = chs[i - 1];
          var b = chs[i];
          if (a.z !== b.z) {
            if (a.z > b.z) { chs.sort(Tilemap.prototype._compareChildOrder); return; }
          } else if (a.y !== b.y) {
            if (a.y > b.y) { chs.sort(Tilemap.prototype._compareChildOrder); return; }
          } else if (a.spriteId > b.spriteId) {
            chs.sort(Tilemap.prototype._compareChildOrder);
            return;
          }
        }
      };
    }

    // Cached compact Game_Map.events(), pre-filtered autorun CEs, and per-map Switch/Var
    // page-condition dependency index stored in a WeakMap (ZERO own properties on $gameMap so
    // JsonEx.stringify save files stay 100% vanilla and never choke on Object.create(null)!).
    G.__winterHotspotGen = 1;
    function _bumpHotspotGen() {
      var g = (G.__winterHotspotGen + 1) | 0;
      G.__winterHotspotGen = g > 0 ? g : 1;
    }
    var _mwpAutoPopup = false;
    if (typeof PluginManager !== 'undefined' && PluginManager.parameters) {
      var _mwpParam = PluginManager.parameters('MessageWindowPopup');
      if (_mwpParam) {
        var _apStr = String(_mwpParam['自動設定'] || _mwpParam['AutoPopup'] || '').toLowerCase();
        _mwpAutoPopup = (_apStr === 'true' || _apStr === 'on');
      }
    }
    if (typeof Game_Map !== 'undefined' && Game_Map.prototype.setupEvents) {
      var _GM_setupEvents_idx = Game_Map.prototype.setupEvents;
      var _gmDepsMap = new WeakMap();
      function _getGmDeps(gm) {
        var d = _gmDepsMap.get(gm);
        if (!d || d.rawLen !== (gm._events ? gm._events.length : 0)) {
          d = gm._winterBuildEventDeps();
        }
        return d;
      }
      Game_Map.prototype._winterBuildEventDeps = function() {
        var evs = this._events || [];
        var compact = [];
        var swDeps = Object.create(null);
        var varDeps = Object.create(null);
        for (var i = 0, n = evs.length; i < n; i++) {
          var ev = evs[i];
          if (!ev) continue;
          compact.push(ev);
          var dataEv = ev.event ? ev.event() : null;
          var pages = dataEv && dataEv.pages;
          if (!pages) continue;
          var seenSw = Object.create(null);
          var seenVar = Object.create(null);
          for (var pi = 0; pi < pages.length; pi++) {
            var cond = pages[pi] && pages[pi].conditions;
            if (!cond) continue;
            if (cond.switch1Valid && !seenSw[cond.switch1Id]) {
              seenSw[cond.switch1Id] = true;
              (swDeps[cond.switch1Id] || (swDeps[cond.switch1Id] = [])).push(ev);
            }
            if (cond.switch2Valid && !seenSw[cond.switch2Id]) {
              seenSw[cond.switch2Id] = true;
              (swDeps[cond.switch2Id] || (swDeps[cond.switch2Id] = [])).push(ev);
            }
            if (cond.variableValid && !seenVar[cond.variableId]) {
              seenVar[cond.variableId] = true;
              (varDeps[cond.variableId] || (varDeps[cond.variableId] = [])).push(ev);
            }
          }
        }
        var ceSwDeps = Object.create(null);
        var ces = this._commonEvents || [];
        var maxCeId = (typeof $dataCommonEvents !== 'undefined' && $dataCommonEvents) ? $dataCommonEvents.length : 1024;
        for (var j = 0, m = ces.length; j < m; j++) {
          var ce = ces[j];
          var ceData = ce && ce.event ? ce.event() : null;
          if (ceData && ceData.switchId > 0) {
            (ceSwDeps[ceData.switchId] || (ceSwDeps[ceData.switchId] = [])).push(ce);
          }
          if (ce && (ce._commonEventId | 0) >= maxCeId) maxCeId = (ce._commonEventId | 0) + 1;
        }
        var deps = {
          eventsList: compact,
          rawLen: evs.length,
          swDeps: swDeps,
          varDeps: varDeps,
          ceSwDeps: ceSwDeps,
          dirtyEvents: [],
          dirtyCes: [],
          dirtyStamp: 1,
          evStamp: new Int32Array(evs.length + 1),
          ceStamp: new Int32Array(maxCeId + 1),
          fullRefresh: true,
          activeUpdateEvs: null,
          activeUpdateDirty: true
        };
        _gmDepsMap.set(this, deps);
        return deps;
      };
      Game_Map.prototype._winterMarkActiveEventsDirty = function() {
        var d = _gmDepsMap.get(this);
        if (d) d.activeUpdateDirty = true;
      };
      var _evWakeHooks = [
        [Game_Event.prototype, 'refresh'],
        [Game_Event.prototype, 'erase'],
        [Game_Event.prototype, 'start'],
        [Game_Event.prototype, 'lock'],
        [Game_Character.prototype, 'forceMoveRoute'],
        [Game_CharacterBase.prototype, 'locate'],
        [Game_CharacterBase.prototype, 'jump'],
        [Game_CharacterBase.prototype, 'moveStraight'],
        [Game_CharacterBase.prototype, 'moveDiagonally'],
        [Game_CharacterBase.prototype, 'setStepAnime']
      ];
      for (var _eh = 0; _eh < _evWakeHooks.length; _eh++) {
        (function(proto, fn) {
          if (proto && typeof proto[fn] === 'function') {
            var _o = proto[fn];
            var bumpHs = (proto === Game_Event.prototype && (fn === 'refresh' || fn === 'erase'));
            proto[fn] = function() {
              if (typeof $gameMap !== 'undefined' && $gameMap && $gameMap._winterMarkActiveEventsDirty) {
                $gameMap._winterMarkActiveEventsDirty();
              }
              if (bumpHs) _bumpHotspotGen();
              return _o.apply(this, arguments);
            };
          }
        })(_evWakeHooks[_eh][0], _evWakeHooks[_eh][1]);
      }
      Game_Map.prototype.setupEvents = function() {
        _GM_setupEvents_idx.call(this);
        this._winterBuildEventDeps();
        _bumpHotspotGen();
      };
      Game_Map.prototype.events = function() {
        return _getGmDeps(this).eventsList;
      };
      Game_Map.prototype.requestRefresh = function() {
        this._needsRefresh = true;
        var d = _gmDepsMap.get(this);
        if (d) d.fullRefresh = true;
      };
      Game_Map.prototype._winterNotifySwitch = function(swId) {
        var d = _gmDepsMap.get(this);
        if (!d) { this.requestRefresh(); return; }
        var evList = d.swDeps[swId];
        var ceList = d.ceSwDeps[swId];
        if (!evList && !ceList) return;
        if (!d.fullRefresh) {
          var st = d.dirtyStamp;
          if (evList) {
            var de = d.dirtyEvents;
            var evSt = d.evStamp;
            for (var i = 0; i < evList.length; i++) {
              var ev = evList[i];
              var eid = ev._eventId | 0;
              if (eid > 0 && eid < evSt.length) {
                if (evSt[eid] === st) continue;
                evSt[eid] = st;
              }
              de.push(ev);
            }
          }
          if (ceList) {
            var dc = d.dirtyCes;
            var ceSt = d.ceStamp;
            for (var j = 0; j < ceList.length; j++) {
              var ce = ceList[j];
              var cid = ce._commonEventId | 0;
              if (cid > 0 && cid < ceSt.length) {
                if (ceSt[cid] === st) continue;
                ceSt[cid] = st;
              }
              dc.push(ce);
            }
          }
        }
        this._needsRefresh = true;
      };
      Game_Map.prototype._winterNotifyVar = function(varId) {
        var d = _gmDepsMap.get(this);
        if (!d) { this.requestRefresh(); return; }
        var evList = d.varDeps[varId];
        if (!evList) return;
        if (!d.fullRefresh) {
          var st = d.dirtyStamp;
          var de = d.dirtyEvents;
          var evSt = d.evStamp;
          for (var i = 0; i < evList.length; i++) {
            var ev = evList[i];
            var eid = ev._eventId | 0;
            if (eid > 0 && eid < evSt.length) {
              if (evSt[eid] === st) continue;
              evSt[eid] = st;
            }
            de.push(ev);
          }
        }
        this._needsRefresh = true;
      };
      Game_Map.prototype.refresh = function() {
        var d = _getGmDeps(this);
        var evs = d.eventsList;
        if (d.fullRefresh) {
          for (var i = 0, n = evs.length; i < n; i++) evs[i].refresh();
          var ces = this._commonEvents;
          for (var j = 0, m = ces.length; j < m; j++) ces[j].refresh();
          this.refreshTileEvents();
          d.dirtyEvents.length = 0;
          d.dirtyCes.length = 0;
        } else {
          var de = d.dirtyEvents;
          var anyPageChanged = false;
          for (var k = 0; k < de.length; k++) {
            var e = de[k];
            var prevPg = e._pageIndex;
            e.refresh();
            if (e._pageIndex !== prevPg) anyPageChanged = true;
          }
          de.length = 0;
          var dc = d.dirtyCes;
          for (var q = 0; q < dc.length; q++) dc[q].refresh();
          dc.length = 0;
          if (anyPageChanged) this.refreshTileEvents();
        }
        var nextSt = (d.dirtyStamp + 1) | 0;
        if (nextSt <= 0) {
          d.evStamp.fill(0);
          d.ceStamp.fill(0);
          nextSt = 1;
        }
        d.dirtyStamp = nextSt;
        d.fullRefresh = false;
        this._needsRefresh = false;
        _bumpHotspotGen();
      };
      Game_Map.prototype.refreshTileEvents = function() {
        var evs = this.events();
        var out = [];
        for (var i = 0, n = evs.length; i < n; i++) {
          if (evs[i].isTile()) out.push(evs[i]);
        }
        this.tileEvents = out;
      };
      Game_Map.prototype.setupStartingMapEvent = function() {
        var evs = this.events();
        for (var i = 0, n = evs.length; i < n; i++) {
          var ev = evs[i];
          if (ev._starting) {
            ev.clearStartingFlag();
            this._interpreter.setup(ev.list(), ev.eventId());
            if (typeof $gameSystem !== 'undefined' && $gameSystem) {
              if (_mwpAutoPopup && $gameSystem.setMessagePopup) {
                $gameSystem.setMessagePopup(this._interpreter.eventId());
              } else if ($gameSystem.clearMessagePopupEx) {
                $gameSystem.clearMessagePopupEx(0);
              } else if ($gameSystem.clearMessagePopup) {
                $gameSystem.clearMessagePopup();
              }
            }
            return true;
          }
        }
        return false;
      };
      Game_Map.prototype.isAnyEventStarting = function() {
        var evs = this.events();
        for (var i = 0, n = evs.length; i < n; i++) {
          if (evs[i]._starting) return true;
        }
        return false;
      };
      Game_Map.prototype.eventsXy = function(x, y) {
        var evs = this.events();
        var out = [];
        for (var i = 0, n = evs.length; i < n; i++) {
          if (evs[i].pos(x, y)) out.push(evs[i]);
        }
        return out;
      };
      Game_Map.prototype.eventsXyNt = function(x, y) {
        var evs = this.events();
        var out = [];
        for (var i = 0, n = evs.length; i < n; i++) {
          if (evs[i].posNt(x, y)) out.push(evs[i]);
        }
        return out;
      };
      // Pre-filtered autorun CommonEvents cache (0 autorun CEs in Winter Memories -> O(1)!)
      Game_Map.prototype.setupAutorunCommonEvent = function() {
        var ceAll = $dataCommonEvents;
        if (!ceAll) return false;
        if (ceAll._winterAutorunList === undefined) {
          var ar = [];
          for (var i = 1, n = ceAll.length; i < n; i++) {
            var ev = ceAll[i];
            if (ev && ev.trigger === 1) ar.push(ev);
          }
          Object.defineProperty(ceAll, '_winterAutorunList', {
            value: ar, writable: true, enumerable: false, configurable: true
          });
        }
        var arList = ceAll._winterAutorunList;
        for (var j = 0, m = arList.length; j < m; j++) {
          var ae = arList[j];
          if ($gameSwitches.value(ae.switchId)) {
            this._interpreter.setup(ae.list);
            setWinterCeId(this._interpreter, ae.id | 0);
            return true;
          }
        }
        return false;
      };
    }

    // Value-equality short-circuit + dependency-indexed notify on Game_Switches & Game_Variables
    // (preserves DTextPicture._changedVariables tracking verbatim!).
    if (typeof Game_Switches !== 'undefined' && Game_Switches.prototype.clear) {
      var _GS_clear_deps = Game_Switches.prototype.clear;
      Game_Switches.prototype.clear = function() {
        _GS_clear_deps.call(this);
        _bumpHotspotGen();
        if (typeof $gameMap !== 'undefined' && $gameMap) {
          if (_gmDepsMap) {
            var d = _gmDepsMap.get($gameMap);
            if (d) d.fullRefresh = true;
          }
          if ($gameMap.requestRefresh) $gameMap.requestRefresh();
        }
      };
    }
    if (typeof Game_Switches !== 'undefined' && Game_Switches.prototype.setValue) {
      Game_Switches.prototype.setValue = function(switchId, value) {
        if (switchId > 0 && switchId < $dataSystem.switches.length) {
          var bv = !!value;
          if (!!this._data[switchId] === bv) return;
          this._data[switchId] = bv;
          _bumpHotspotGen();
          if (W.fullRamMode && switchId === 1160 && !bv &&
              typeof $gameMap !== 'undefined' && $gameMap && $gameMap.mapId && $gameMap.mapId() === 10 &&
              G._winterPrewarmMap10HouseSlots) {
            G._winterPrewarmMap10HouseSlots();
          }
          if (typeof $gameMap !== 'undefined' && $gameMap && $gameMap._winterNotifySwitch) {
            $gameMap._winterNotifySwitch(switchId);
          } else {
            this.onChange();
          }
        }
      };
    }
    if (typeof Game_Variables !== 'undefined' && Game_Variables.prototype.clear) {
      var _GV_clear_deps = Game_Variables.prototype.clear;
      Game_Variables.prototype.clear = function() {
        _GV_clear_deps.call(this);
        _bumpHotspotGen();
        if (typeof $gameMap !== 'undefined' && $gameMap) {
          if (_gmDepsMap) {
            var d = _gmDepsMap.get($gameMap);
            if (d) d.fullRefresh = true;
          }
          if ($gameMap.requestRefresh) $gameMap.requestRefresh();
        }
      };
    }
    if (typeof Game_Variables !== 'undefined' && Game_Variables.prototype.setValue) {
      Game_Variables.prototype.setValue = function(variableId, value) {
        if (variableId > 0 && variableId < $dataSystem.variables.length) {
          if (typeof value === 'number') value = Math.floor(value);
          var prev = this._data[variableId];
          if (prev === value || (prev === undefined && value === 0)) return;
          if (this.getChangedVariables) {
            this._changedVariables = this.getChangedVariables();
            if (this._changedVariables.indexOf(variableId) < 0) {
              this._changedVariables.push(variableId);
            }
          }
          this._data[variableId] = value;
          if (variableId !== 39 && variableId !== 40) {
            _bumpHotspotGen();
            if (W.fullRamMode && (variableId === 41 || variableId === 158) &&
                typeof $gameMap !== 'undefined' && $gameMap && $gameMap._mapId === 10 &&
                G._winterPrewarmMap10HouseSlots) {
              G._winterPrewarmMap10HouseSlots();
            }
          }
          if (typeof $gameMap !== 'undefined' && $gameMap && $gameMap._winterNotifyVar) {
            $gameMap._winterNotifyVar(variableId);
          } else {
            this.onChange();
          }
        }
      };
    }
    if (typeof Game_Party !== 'undefined' && Game_Party.prototype.gainItem) {
      var _GP_gainItem_hs = Game_Party.prototype.gainItem;
      Game_Party.prototype.gainItem = function() {
        _bumpHotspotGen();
        return _GP_gainItem_hs.apply(this, arguments);
      };
    }

    // Chronus zero-delta addTime(0) guard + Window_Chronus identical-text redraw skip
    // (eliminates 60 FPS FreeType redraws & 16 GPU uploads/sec when 自然時間加算 === 0!).
    if (typeof Game_Chronus !== 'undefined' && Game_Chronus.prototype.update) {
      var _GCh_update = Game_Chronus.prototype.update;
      Game_Chronus.prototype.update = function() {
        var hasNamed = false;
        var nt = this._namedTimers;
        if (nt) { for (var _k in nt) { hasNamed = true; break; } }
        if (!this._realTime && this._timeAutoAdd === 0 &&
            (!this._timers || this._timers.length === 0) && !hasNamed) {
          if (this._prevHour !== this.getHour()) {
            this.updateEffect();
          }
          return;
        }
        _GCh_update.call(this);
      };
      var _GCh_addTime = Game_Chronus.prototype.addTime;
      Game_Chronus.prototype.addTime = function(value) {
        var delta = (arguments.length === 0) ? this._timeAutoAdd : value;
        if (delta === 0 && !this._realTime) {
          this._frameCount = 0;
          return;
        }
        _GCh_addTime.apply(this, arguments);
      };
    }
    if (typeof Window_Chronus !== 'undefined' && Window_Chronus.prototype.refresh) {
      var _WCh_refresh = Window_Chronus.prototype.refresh;
      Window_Chronus.prototype.refresh = function() {
        var d1 = this.getDateFormat(1);
        var d2 = this.getDateFormat(2);
        if (this._winterLastD1 === d1 && this._winterLastD2 === d2 && this.contents) {
          return;
        }
        this._winterLastD1 = d1;
        this._winterLastD2 = d2;
        _WCh_refresh.call(this);
      };
    }

    // MOG_Weather_EX hoisted-invariant particle loop (eliminates ~2,400 JS calls/frame on Map017/Map023/snow!)
    if (typeof SpriteWeatherEX !== 'undefined' && SpriteWeatherEX.prototype.update) {
      SpriteWeatherEX.prototype.update = function() {
        var data = $gameSystem && $gameSystem._weatherEX_Data ? $gameSystem._weatherEX_Data[this._id] : null;
        if (!data || data.mode < 0) {
          this.visible = false;
          return;
        }
        var mode = data.mode;
        var inBattle = $gameParty.inBattle();
        if (inBattle && (mode === 34 || mode === 35)) {
          this.visible = false;
          return;
        }
        if (!this._camCheck && inBattle) {
          this._camCheck = true;
          if (Imported.MOG_BattleCameraFrontal) this.setFrontalCamera();
          if (Imported.MOG_BattleCamera) this.setCamScreen();
          for (var ci = 0; ci < this._sprites.length; ci++) {
            this.refreshWeather(this._sprites[ci], true);
          }
        }
        if (!this._imgChecked && this._image && this._image.width > 0) {
          this.checkImgPar();
        }
        var sprites = this._sprites;
        var n = sprites.length;
        if (n === 0) return;
        var spd = data.speed * 0.01;
        var animated = data.frames > 1;
        var fixScreenMode = (mode === 21);
        var sx = (fixScreenMode || inBattle) ? 0 : ($gameMap._displayX * $gameMap.tileWidth());
        var sy = (fixScreenMode || inBattle) ? 0 : ($gameMap._displayY * $gameMap.tileHeight());
        var cam0 = this._cam[0];
        var cam1 = this._cam[1];
        var srx = this._screenRX;
        var sry = this._screenRY;
        var waitVal = data.wait;

        // Ultra-fast hoisted path for Snow 1 & Snow 2 (modes 9 & 10 — Map017 Title, Map023 Prologue, outdoor snow).
        // Also fuses worldTransform computation onto each particle when parent transform is axis-aligned,
        // avoiding a redundant 60-particle traversal during Graphics.render!
        if ((mode === 9 || mode === 10) && !inBattle) {
          var fuseWt = (this.rotation === 0 && this.scale.x === 1 && this.scale.y === 1 &&
                        this.pivot.x === 0 && this.pivot.y === 0 && this.visible &&
                        !(typeof $gameScreen !== 'undefined' && $gameScreen &&
                          Math.abs($gameScreen._shake || 0) > 1e-4));
          var ptx = this.position.x, pty = this.position.y, palph = this.alpha;
          if (fuseWt && this.parent) {
            var pp = this.parent;
            while (pp) {
              if (pp.rotation !== 0 || pp.scale.x !== 1 || pp.scale.y !== 1 ||
                  pp.pivot.x !== 0 || pp.pivot.y !== 0) { fuseWt = false; break; }
              ptx += pp.position.x; pty += pp.position.y; palph *= pp.alpha;
              if (!pp.visible) { fuseWt = false; break; }
              pp = pp.parent;
            }
          }
          for (var i = 0; i < n; i++) {
            var sp = sprites[i];
            if (animated && sp._frames[3] === 0) this.getAnimeData(sp);
            var ani = sp._ani;
            if (ani[6] > 0) ani[6]--;
            if (ani[7] > 0) {
              sp.visible = false;
              sp.worldVisible = false;
              ani[7]--;
              continue;
            }
            sp.visible = true;
            sp._wait = waitVal;
            var nx = sp._realX + sp._sx * spd;
            var ny = sp._realY + sp._sy * spd;
            sp._realX = nx;
            sp._realY = ny;
            var px = nx - sx;
            var py = ny - sy;
            sp.position.x = px;
            sp.position.y = py;
            var rot = sp.rotation + sp._rt * spd;
            sp.rotation = rot;
            var op = sp.opacity + 25 + sp._op;
            if (op > 255) op = 255; else if (op < 0) op = 0;
            sp.opacity = op;
            if (animated && sp._frames[3] > 0) this.updateAnime(sp);
            var scx = sp.scale.x, scy = sp.scale.y;
            var fw = sp._texture ? sp._texture._frame.width : 0;
            var fh = sp._texture ? sp._texture._frame.height : 0;
            var sw = (scx < 0 ? -scx : scx) * fw;
            var sh = (scy < 0 ? -scy : scy) * fh;
            if (px < -(sw + cam0 + 96) || px > (srx + sw + cam0 + 96) ||
                py < -(sh + cam1 + 96) || py > (sry + sh + cam1 + 96)) {
              this.refreshWeather(sp, false);
              px = sp.position.x; py = sp.position.y;
              rot = sp.rotation; scx = sp.scale.x; scy = sp.scale.y;
            }
            if (fuseWt) {
              var wt = sp.worldTransform;
              if (!rot) {
                wt.a = scx; wt.b = 0; wt.c = 0; wt.d = scy;
              } else {
                var cr = Math.cos(rot), sr = Math.sin(rot);
                wt.a = cr * scx; wt.b = sr * scx;
                wt.c = -sr * scy; wt.d = cr * scy;
              }
              wt.tx = px + ptx;
              wt.ty = py + pty;
              sp.worldAlpha = sp.alpha * palph;
              sp.worldVisible = true;
            }
          }
          if (fuseWt) {
            this._winterSkipChildTransformFrame = Graphics.frameCount;
          }
          return;
        }

        // General hoisted path for all remaining MOG_Weather_EX modes
        var needPos = !(mode === 28 || (mode >= 31 && mode <= 35));
        for (var j = 0; j < n; j++) {
          var s = sprites[j];
          if (animated && s._frames[3] === 0) this.getAnimeData(s);
          if (s._ani[6] > 0) s._ani[6]--;
          if (s._ani[7] > 0) {
            s.visible = false;
            s._ani[7]--;
            continue;
          }
          s.visible = true;
          if (Imported.MOG_BattleCameraFrontal && !s.refreshMove && inBattle) this.refreshTilingMove(s);
          this.updateEffects(s);
          if (needPos) {
            s._realX += s._sx * spd;
            s._realY += s._sy * spd;
            s.position.x = s._realX - sx;
            s.position.y = s._realY - sy;
          }
          s.rotation += s._rt * spd;
          s.opacity += s._op;
          if (animated && s._frames[3] > 0) this.updateAnime(s);
          if (!fixScreenMode) {
            var sw2 = s.width;
            var sh2 = s.height;
            if (s.position.x < -(sw2 + cam0 + 96) || s.position.x > (srx + sw2 + cam0 + 96) ||
                s.position.y < -(sh2 + cam1 + 96) || s.position.y > (sry + sh2 + cam1 + 96)) {
              this.refreshWeather(s, false);
            }
          }
        }
      };
    }

    if (typeof Game_Followers !== 'undefined' && Game_Followers.prototype.update) {
      Game_Followers.prototype.update = function() {
        if (this._gathering) {
          if (!this.areMoving()) this.updateMove();
          if (this.areGathered()) this._gathering = false;
        }
        var data = this._data;
        var pTrans = (typeof $gamePlayer !== 'undefined' && $gamePlayer) ? $gamePlayer.isTransparent() : false;
        for (var i = 0, n = data.length; i < n; i++) {
          var f = data[i];
          if (!this._gathering && !f.isVisible() && f._x === f._realX && f._y === f._realY && f._jumpCount === 0) {
            if (f._transparent !== pTrans) f.setTransparent(pTrans);
            continue;
          }
          f.update();
        }
      };
    }

    if (typeof Game_Map !== 'undefined' && Game_Map.prototype.updateEvents) {
      Game_Map.prototype.updateEvents = function() {
        var d = (typeof _getGmDeps === 'function') ? _getGmDeps(this) : null;
        if (d) {
          if (d.activeUpdateDirty || !d.activeUpdateEvs) {
            var evs = d.eventsList;
            var act = [];
            for (var i = 0, n = evs.length; i < n; i++) {
              var ev = evs[i];
              if (ev._interpreter || ev._trigger === 3 || ev._moveType !== 0 || ev._moveRouteForcing ||
                  ev._x !== ev._realX || ev._y !== ev._realY || ev._jumpCount !== 0 ||
                  ev._stepAnime || ev._pattern !== ev._originalPattern || ev._locked) {
                act.push(ev);
              }
            }
            d.activeUpdateEvs = act;
            d.activeUpdateDirty = false;
          }
          var aevs = d.activeUpdateEvs;
          for (var ai = 0, an = aevs.length; ai < an; ai++) {
            aevs[ai].update();
          }
        } else {
          var evs2 = this.events();
          for (var i2 = 0, n2 = evs2.length; i2 < n2; i2++) {
            evs2[i2].update();
          }
        }
        var ces = this._commonEvents;
        for (var j = 0, m = ces.length; j < m; j++) {
          var ce = ces[j];
          if (ce._interpreter) ce.update();
        }
      };
    }
    // Same-frame loop-animation continuity guard: if a looping animation slot is replaced and
    // switched back to the exact same (name, cellNumber, direction) within the same frame,
    // restore (_cellCount, _frameCount) seamlessly.
    if (typeof Game_Map !== 'undefined' && Game_Map.prototype.update &&
        !Game_Map.prototype._winterAnimContHooked) {
      var _GM_update_cont = Game_Map.prototype.update;
      var _animSnaps = [];
      Game_Map.prototype.update = function(sceneActive) {
        var gs = (typeof $gameScreen !== 'undefined') ? $gameScreen : null;
        var pics = (gs && gs._pictures) ? gs._pictures : null;
        var snapCount = 0;
        if (pics) {
          var rids = _getActivePicRids(gs);
          for (var ri = 0, rn = rids.length; ri < rn; ri++) {
            var i = rids[ri];
            var p = pics[i];
            if (p && p._animationFlg && p._loopFlg && p._cellNumber > 1 && p._name) {
              var s = _animSnaps[snapCount];
              if (!s) {
                s = { rid: 0, pic: null, name: '', cellNumber: 1, direction: '',
                      animType: 0, frameNumber: 1, cellCount: 0, frameCount: 0 };
                _animSnaps[snapCount] = s;
              }
              s.rid = i;
              s.pic = p;
              s.name = p._name;
              s.cellNumber = p._cellNumber;
              s.direction = p._direction;
              s.animType = p._animationType;
              s.frameNumber = p._frameNumber;
              s.cellCount = p._cellCount;
              s.frameCount = p._frameCount;
              snapCount++;
            }
          }
        }
        _GM_update_cont.apply(this, arguments);
        if (snapCount > 0 && gs && gs._pictures) {
          var curPics = gs._pictures;
          for (var k = 0; k < snapCount; k++) {
            var sn = _animSnaps[k];
            var cur = curPics[sn.rid];
            if (cur && cur !== sn.pic && cur._animationFlg && cur._loopFlg &&
                cur._name === sn.name && cur._cellNumber === sn.cellNumber &&
                cur._direction === sn.direction &&
                cur._animationType === sn.animType &&
                cur._frameNumber === sn.frameNumber &&
                cur._cellCount === 0 && cur._frameCount <= 1) {
              cur._cellCount = sn.cellCount;
              cur._frameCount = sn.frameCount;
            }
            sn.pic = null;
          }
        }
      };
      Game_Map.prototype._winterAnimContHooked = true;
    }
    // Window_MapHpGauge idle short-circuit
    if (typeof Window_MapHpGauge !== 'undefined' && Window_MapHpGauge.prototype.update &&
        !Window_MapHpGauge.prototype._winterIdleHooked) {
      var _WMHG_update = Window_MapHpGauge.prototype.update;
      Window_MapHpGauge.prototype.update = function() {
        if ((!this.visible || this._openness <= 0) && !this._opening && !this._closing) {
          if (!this.updateVisibility()) return;
        }
        _WMHG_update.call(this);
      };
      Window_MapHpGauge.prototype._winterIdleHooked = true;
    }
    WindowLayer.prototype._winterCullUpdateHooked = true;
  }

  // 18. Cull blank Sprite_Character updates (preserving Frame-1 updateBitmap so MessageWindowPopup
  //     always initializes _size=[48,48] on blank bubble anchor events across all 123 maps!)
  if (G.__winterPluginsLoaded && typeof Sprite_Character !== 'undefined' &&
      Sprite_Character.prototype.update && !Sprite_Character.prototype._winterCullHooked) {
    var _SC_update = Sprite_Character.prototype.update;
    Sprite_Character.prototype.update = function() {
      var c = this._character;
      var curTsId = (typeof $gameMap !== 'undefined' && $gameMap && $gameMap.tilesetId)
        ? $gameMap.tilesetId() : 0;
      if (!c || (!c._characterName && !c._tileId &&
                 this._characterName === '' && !this._tileId && this._tilesetId === curTsId &&
                 !c.isAnimationPlaying() && !c.isBalloonPlaying() &&
                 !this._balloonSprite &&
                 !(this._damages && this._damages.length) && !this._popupFlash &&
                 !(c.isDamagePopupRequested && c.isDamagePopupRequested()) &&
                 !(this._popups && this._popups.length) &&
                 !(this._damageSprites && this._damageSprites.length) &&
                 !(this._animationSprites && this._animationSprites.length))) {
        this.visible = false;
        return;
      }
      _SC_update.call(this);
    };
    Sprite_Character.prototype._winterCullHooked = true;
  }

  // 19. Cull erased / idle stationary Game_Event updates (never skips Autorun, Parallel, moving, or step-anime).
  if (G.__winterPluginsLoaded && typeof Game_Event !== 'undefined' &&
      Game_Event.prototype.update && !Game_Event.prototype._winterCullHooked) {
    var _GE_update = Game_Event.prototype.update;
    Game_Event.prototype.update = function() {
      if (this._erased) {
        if (this._interpreter) this._interpreter = null;
        return;
      }
      if (this._pageIndex < 0 ||
          (this._trigger < 3 && !this._starting && !this._moveRouteForcing &&
           this._moveType === 0 && this._stopCount > 0 && this.isStopping() &&
           !this.isAnimationPlaying() && !this.isBalloonPlaying() && !this.hasStepAnime())) {
        if (this._stopCount < 1000000) this._stopCount++;
        return;
      }
      _GE_update.call(this);
    };
    Game_Event.prototype._winterCullHooked = true;
  }

  // 20. PictureCallCommon + PictureDrag + PictureZIndex fused Sprite_Picture fast paths
  if (G.__winterPluginsLoaded && typeof Scene_Base !== 'undefined') {
    // Guard PictureDrag.js Scene_Base.pictureDragging & fix forceReleasePicture ReferenceError (`result`)
    if (Scene_Base.prototype.pictureDragging && !Scene_Base.prototype._winterDragGuardHooked) {
      Scene_Base.prototype.pictureDragging = function() {
        var result = [];
        if (this._spriteset && this._spriteset.iteratePictures) {
          this._spriteset.iteratePictures(function(picture) {
            if (picture && (picture._isDragging || picture._startDrag)) result.push(picture._pictureId);
            return true;
          });
        }
        return result;
      };
      Scene_Base.prototype.forceReleasePicture = function() {
        if (this._spriteset && this._spriteset.iteratePictures) {
          this._spriteset.iteratePictures(function(picture) {
            if (picture && picture._isDragging) picture._endDrag = true;
            return true;
          });
        }
      };
      Scene_Base.prototype._winterDragGuardHooked = true;
    }
  }

  if (G.__winterPluginsLoaded && typeof Sprite_Picture !== 'undefined' &&
      Sprite_Picture.prototype.isTouchable && !Sprite_Picture.prototype._winterTouchOptHooked) {
    function _picHasAnyHandler(gs, pid) {
      if (!gs) return false;
      var rid = gs.realPictureId ? gs.realPictureId(pid) : pid;
      var cidArr = gs._pictureCidArray;
      if (cidArr) {
        var cids = cidArr[rid];
        if (cids && cids.length > 0) {
          for (var k = 1; k < cids.length; k++) {
            if (cids[k]) return true;
          }
        }
      }
      if (gs._pictureSidArray && gs._pictureSidArray[rid]) return true;
      if (gs._picturePidArray && gs._picturePidArray[rid]) return true;
      if (gs._pictureDidArray && (gs._pictureDidArray[rid] || gs._pictureDidArray[pid])) return true;
      return false;
    }

    var _SP_isTouchable = Sprite_Picture.prototype.isTouchable;
    Sprite_Picture.prototype.isTouchable = function() {
      if (!this.bitmap || !this.visible || this.scale.x === 0 || this.scale.y === 0) return false;
      if (!this._holding && !this._isDragging && typeof $gameScreen !== 'undefined' && $gameScreen) {
        if (!_picHasAnyHandler($gameScreen, this._pictureId)) return false;
      }
      return _SP_isTouchable.call(this);
    };

    if (Sprite_Picture.prototype.updateTouch) {
      var _SP_updateTouch = Sprite_Picture.prototype.updateTouch;
      Sprite_Picture.prototype.updateTouch = function() {
        if (!this.visible && !this._wasOnMouse && !this._holding) return;
        if (!this._wasOnMouse && !this._holding && !this._isDragging &&
            typeof $gameScreen !== 'undefined' && $gameScreen &&
            !_picHasAnyHandler($gameScreen, this._pictureId)) {
          return;
        }
        _SP_updateTouch.call(this);
      };
    }

    if (Sprite_Picture.prototype.updateDrag) {
      var _SP_updateDrag = Sprite_Picture.prototype.updateDrag;
      Sprite_Picture.prototype.updateDrag = function() {
        if (!this._isDragging && !this._startDrag && !this._endDrag) return;
        _SP_updateDrag.call(this);
      };
    }

    var _kZeroTone = [0, 0, 0, 0];
    var _kDegToRad = Math.PI / 180;
    Sprite_Picture.prototype.updateTone = function() {
      var pic = this.picture();
      var t = pic ? pic.tone() : null;
      if (!t) {
        if (this._hasToneOrBlend) this.setColorTone(_kZeroTone);
        return;
      }
      var cur = this._colorTone;
      if (!cur || cur[0] !== t[0] || cur[1] !== t[1] || cur[2] !== t[2] || cur[3] !== t[3]) {
        this.setColorTone(t);
      }
    };

    // Single-pass fused Sprite_Picture.prototype.update preserving DTextPicture, PictureAnimation,
    // PictureCallCommon, PictureDrag, MakeScreenCapture, and PictureZIndex compatibility.
    Sprite_Picture.prototype.update = function() {
      if (this.children.length > 0) {
        Sprite.prototype.update.call(this);
      }
      var gs = (typeof $gameScreen !== 'undefined') ? $gameScreen : null;
      var pid = this._pictureId;
      var rid = (gs && gs.realPictureId) ? gs.realPictureId(pid) : pid;
      var picture = gs ? gs._pictures[rid] : null;
      if (!picture) {
        if (this._pictureName) this._pictureName = '';
        if (this.bitmap) this.bitmap = null;
        this.visible = false;
        if (this._bitmaps) this._bitmaps = null;
        if (this._prevSprite) {
          this._prevSprite.visible = false;
          if (this._prevSprite.bitmap) this._prevSprite.bitmap = null;
        }
        this._winterWasAnimated = false;
        this._winterLastAnimCell = -1;
        this._winterLastAnimBmp = null;
        if (this._frameWindow) this.updateFrameWindow();
        if (this._isDragging) {
          this._lastDX = this._curDX = this._lastDY = this._curDY = 0;
          this._isDragging = false;
          if (this._callDelay < 0) this._callDelay = 1;
        }
        if (this._wasOnMouse || this._holding) this.updateTouch();
        if (this.parent && this.parent._winterPicGen !== undefined) {
          this.parent._winterPicGen = -1;
        }
        return;
      }

      var pictureName = picture._name;
      if (this._pictureName !== pictureName) {
        this._pictureName = pictureName;
        this._winterLastAnimCell = -1;
        this._winterLastAnimBmp = null;
        this.loadBitmap();
      }
      this.visible = true;

      var anc = (picture._origin === 0) ? 0 : 0.5;
      if (this.anchor.x !== anc || this.anchor.y !== anc) {
        this.anchor.x = anc;
        this.anchor.y = anc;
      }
      if (picture._shake || picture._outOfScreenShake) {
        this.x = Math.floor(picture.x());
        this.y = Math.floor(picture.y());
      } else {
        this.x = Math.floor(picture._x);
        this.y = Math.floor(picture._y);
      }
      this.scale.x = picture._scaleX * 0.01;
      this.scale.y = picture._scaleY * 0.01;

      var t = picture._tone;
      if (!t) {
        if (this._hasToneOrBlend) this.setColorTone(_kZeroTone);
      } else {
        var cur = this._colorTone;
        if (!cur || cur[0] !== t[0] || cur[1] !== t[1] || cur[2] !== t[2] || cur[3] !== t[3]) {
          this.setColorTone(t);
        }
      }

      this.opacity = picture._opacity;
      this.blendMode = picture._blendMode;
      this.rotation = picture._angle * _kDegToRad;

      if (this._frameWindow) this.updateFrameWindow();

      if (pictureName && picture._cellNumber > 1) {
        this._winterWasAnimated = true;
        var dir = picture._direction;
        if ((dir === '連番' || dir === 'N') &&
            (!this._bitmaps || this._bitmaps.length !== picture._cellNumber)) {
          this.loadAnimationBitmap();
        }
        if (this.isBitmapReady()) {
          var cell = picture.cell;
          if (this._winterLastAnimCell !== cell || this._winterLastAnimBmp !== this.bitmap ||
              (dir === '連番' || dir === 'N')) {
            this.updateAnimationFrame(this, cell);
            this._winterLastAnimCell = cell;
            this._winterLastAnimBmp = this.bitmap;
          }
          if (picture.isNeedFade && picture.isNeedFade()) this.updateFading();
        }
      } else if (this._winterWasAnimated) {
        if (this._bitmaps && this._bitmaps[0] && this.bitmap !== this._bitmaps[0]) {
          this.bitmap = this._bitmaps[0];
        }
        if (this.isBitmapReady()) {
          this.setFrame(0, 0, this.bitmap.width, this.bitmap.height);
          if (this._prevSprite) {
            this._prevSprite.visible = false;
            if (this._prevSprite.bitmap) this._prevSprite.bitmap = null;
          }
          this._bitmaps = null;
          this._winterLastAnimCell = -1;
          this._winterLastAnimBmp = null;
          this._winterWasAnimated = false;
        }
      }

      // PictureCallCommon touch tracking
      var cidArr = gs._pictureCidArray;
      var cids = cidArr ? cidArr[rid] : null;
      if (this._wasOnMouse || (cids && (cids[4] || cids[5]))) {
        this.updateMouseMove();
      }
      var sidArr = gs._pictureSidArray;
      if (sidArr && sidArr[rid] > 0 && TouchInput.isPressed()) {
        this.updateStroke();
      }
      var pidArr = gs._picturePidArray;
      if (pidArr && pidArr[rid] > 0) {
        this.updatePointer();
      }

      // PictureDrag
      if (this._isDragging || this._startDrag || this._endDrag) {
        this.updateDrag();
      }

      // Optional TkoolMV_PluginCommandBook explicit z-sort (never disturbs PictureZIndex)
      var newZ = picture.z;
      if (newZ !== undefined && newZ != this.z) {
        this.z = newZ;
        gs.needsSortPictures = true;
      }
      if (picture._frameWidth || picture._frameHeight || picture._frameX || picture._frameY) {
        if (picture.isValidFrame && picture.isValidFrame()) {
          this.setFrame(picture._frameX, picture._frameY, picture._frameWidth, picture._frameHeight);
        }
      }
    };

    if (Sprite_Picture.prototype.callTouch) {
      // Two-pass focus-priority support (`passMode`: 0=both with action-first, 1=non-focus actions +
      // PictureDrag start/release, 2=focus/hover 4/5/11 only). Preserves PictureDrag.js even when
      // `$gameScreen.getPictureCid(pid)` is empty!
      var _kHoverTriggers = [4, 5, 11];
      Sprite_Picture.prototype.callTouch = function(passMode) {
        var commandIds = $gameScreen.getPictureCid(this._pictureId);
        var mode = passMode | 0;
        var fired = false;
        if (commandIds && !SceneManager.isNextScene(Scene_Battle)) {
          var handlers = this._triggerHandler;
          var n = Math.min(commandIds.length, handlers.length);
          if (mode !== 2) {
            for (var i = 1; i < n; i++) {
              if (i === 4 || i === 5 || i === 11 || !commandIds[i]) continue;
              var handler = handlers[i];
              if (handler && handler.call(this) && !this.isTransparent()) {
                this._onMouse = false;
                this._outMouse = false;
                this.fireTouchEvent(commandIds, i);
                if (typeof $gameTemp !== 'undefined' && $gameTemp) {
                  $gameTemp._winterHoverPicCommonId = 0;
                }
                fired = true;
                break;
              }
            }
          }
          if (!fired && mode !== 1) {
            for (var fi = 0; fi < 3; fi++) {
              var f = _kHoverTriggers[fi];
              if (f >= n || !commandIds[f]) continue;
              var fh = handlers[f];
              // Preserve PictureCallCommon.js:816: onFocus(4)/outFocus(5) check transparency in
              // updateMouseMove, while isMoved(11) requires !this.isTransparent().
              if (fh && fh.call(this) && (f !== 11 || !this.isTransparent())) {
                this.fireTouchEvent(commandIds, f);
                if (typeof $gameTemp !== 'undefined' && $gameTemp) {
                  $gameTemp._winterHoverPicCommonId = commandIds[f];
                }
                fired = true;
                break;
              }
            }
          }
        }
        // PictureDrag.js drag start / drag release (must run on Pass 1 even if !commandIds)
        if (mode !== 2 && this.Draggable && this.Draggable()) {
          var draggingCount = (typeof SceneManager !== 'undefined' && SceneManager.pictureDragging)
            ? SceneManager.pictureDragging().length : 0;
          if (this.isTriggered && this.isTriggered() && !this.isTransparent() && draggingCount === 0) {
            if (typeof $gameMap !== 'undefined' && $gameMap && !$gameMap.isEventRunning() &&
                typeof $gameMessage !== 'undefined' && $gameMessage && !$gameMessage.isBusy()) {
              this._startDrag = true;
              if (typeof $gameTemp !== 'undefined' && $gameTemp && $gameTemp.clearDestination) {
                $gameTemp.clearDestination();
              }
              fired = true;
            }
          } else if (this._isDragging && typeof TouchInput !== 'undefined' && TouchInput.isReleased()) {
            this._endDrag = true;
            if (typeof $gameTemp !== 'undefined' && $gameTemp && $gameTemp.clearDestination) {
              $gameTemp.clearDestination();
            }
            if (this.releaseEX && this.releaseEX() && this.isTouchPosInRect && !this.isTouchPosInRect()) {
              if (commandIds && commandIds[6]) this.fireTouchEvent(commandIds, 6);
            }
            fired = true;
          }
        }
        return fired;
      };
    }

    // Store hover-origin interpreter flag in a WeakMap (ZERO own property on $gameMap._interpreter
    // so JsonEx.stringify `.rpgsave` stays 100% vanilla) and mirror map interpreter state to global.
    var _interpFromHoverMap = new WeakMap();
    G.__winterMapInterpFromHover = false;
    if (typeof Game_Interpreter !== 'undefined' && Game_Interpreter.prototype.clear) {
      var _GI_clear_hover = Game_Interpreter.prototype.clear;
      Game_Interpreter.prototype.clear = function() {
        _GI_clear_hover.call(this);
        _interpFromHoverMap.delete(this);
        if (typeof $gameMap !== 'undefined' && $gameMap && this === $gameMap._interpreter) {
          G.__winterMapInterpFromHover = false;
        }
      };
    }
    if (typeof Game_Interpreter !== 'undefined' && Game_Interpreter.prototype.terminate) {
      var _GI_term_hover = Game_Interpreter.prototype.terminate;
      Game_Interpreter.prototype.terminate = function() {
        _GI_term_hover.call(this);
        _interpFromHoverMap.delete(this);
        if (typeof $gameMap !== 'undefined' && $gameMap && this === $gameMap._interpreter) {
          G.__winterMapInterpFromHover = false;
        }
      };
    }

    if (typeof Game_Map !== 'undefined' && Game_Map.prototype.setupPictureCommonEvent) {
      var _GM_setupPicCe = Game_Map.prototype.setupPictureCommonEvent;
      Game_Map.prototype.setupPictureCommonEvent = function() {
        var cid = (typeof $gameTemp !== 'undefined' && $gameTemp && $gameTemp.pictureCommonId)
          ? $gameTemp.pictureCommonId() : 0;
        var hoverCid = (typeof $gameTemp !== 'undefined' && $gameTemp)
          ? ($gameTemp._winterHoverPicCommonId || 0) : 0;
        var ok = _GM_setupPicCe.call(this);
        if (typeof $gameTemp !== 'undefined' && $gameTemp) {
          $gameTemp._winterHoverPicCommonId = 0;
        }
        if (ok && this._interpreter) {
          if (cid > 0) setWinterCeId(this._interpreter, cid | 0);
          var isHover = (cid > 0 && cid === hoverCid);
          _interpFromHoverMap.set(this._interpreter, isHover);
          G.__winterMapInterpFromHover = isHover;
        }
        return ok;
      };
    }

    if (typeof Scene_Base !== 'undefined' && Scene_Base.prototype.updateTouchPictures) {
      var pccInvalidSw = getPccInvalidSwitchId();
      Scene_Base.prototype.updateTouchPictures = function() {
        if (pccInvalidSw && $gameSwitches && $gameSwitches.value(pccInvalidSw)) return;
        if (!this._spriteset || !this._spriteset._pictureContainer) return;
        if (G._winterFlushPictureZSort) G._winterFlushPictureZSort(this._spriteset);
        if (G._winterSyncPictureContainerActive) G._winterSyncPictureContainerActive(this._spriteset);
        var pcont = this._spriteset._pictureContainer;
        var chs = pcont._winterActiveCh || pcont.children;
        if (!Array.isArray(chs) || typeof $gameScreen === 'undefined' || !$gameScreen) return;
        var cidArr = $gameScreen._pictureCidArray;
        var didArr = $gameScreen._pictureDidArray;
        // Pass 1: non-focus click/press & PictureDrag start/release ahead of hover 4/5/11.
        for (var i = chs.length - 1; i >= 0; i--) {
          var sp = chs[i];
          if (!sp || !sp.visible) continue;
          var pid = sp._pictureId;
          var rid = $gameScreen.realPictureId ? $gameScreen.realPictureId(pid) : pid;
          var hasC = cidArr && cidArr[rid] && cidArr[rid].length > 0;
          var hasD = didArr && (didArr[rid] || didArr[pid]);
          if (!hasC && !hasD && !sp._isDragging) continue;
          if (sp.callTouch && sp.callTouch(1)) return;
          if ($gameTemp && $gameTemp.pictureCommonId && $gameTemp.pictureCommonId() !== 0) return;
        }
        // Pass 2: focus/hover enter/leave/move (4/5/11) only when no click/drag trigger fired this frame.
        for (var j = chs.length - 1; j >= 0; j--) {
          var sp2 = chs[j];
          if (!sp2 || !sp2.visible) continue;
          var pid2 = sp2._pictureId;
          var rid2 = $gameScreen.realPictureId ? $gameScreen.realPictureId(pid2) : pid2;
          var hasC2 = cidArr && cidArr[rid2] && cidArr[rid2].length > 0;
          if (!hasC2) continue;
          if (sp2.callTouch && sp2.callTouch(2)) return;
          if ($gameTemp && $gameTemp.pictureCommonId && $gameTemp.pictureCommonId() !== 0) return;
        }
      };
    }

    Sprite_Picture.prototype._winterTouchOptHooked = true;
  }
  if (G.__winterPluginsLoaded && typeof SceneManager !== 'undefined' && SceneManager.updateMousePointer) {
    SceneManager.updateMousePointer = function() {};
  }

  // 21. Full-RAM parsed large-map cache (LRU of 2 maps > 1 MiB, e.g. 22 MiB Map010.json) +
  //     bounded Core 1 prewarm (img/system/*, map_Arrow*, 18 used anims with Holy3/hukihuki first,
  //     dynamic MAP1/D_<slotVar>_*_0000 house slots; strict Applet 24 MiB budget).
  if (G.__winterPluginsLoaded && typeof DataManager !== 'undefined' &&
      DataManager.onLoad && !DataManager._winterPrefetchHooked) {
    DataManager._winterLoadingMapId = 0;
    DataManager._winterTitlePrewarmed = false;
    var _largeMapLru = []; // [{ mapId, data }], max 2 entries > 1 MiB (Full-RAM only)
    var kLargeMapMinBytes = 1024 * 1024;
    var kLargeMapMaxEntries = 2;

    if (DataManager.loadDataFile) {
      var _DM_loadDataFile = DataManager.loadDataFile;
      DataManager.loadDataFile = function(name, src) {
        if (name === '$dataMap' && W.fullRamMode && DataManager._winterLoadingMapId > 0) {
          var targetMapId = DataManager._winterLoadingMapId | 0;
          var xhr = new XMLHttpRequest();
          var url = 'data/' + src;
          xhr.open('GET', url);
          xhr.overrideMimeType('application/json');
          xhr.onload = function() {
            if (xhr.status < 400) {
              var rawLen = xhr.responseText ? xhr.responseText.length : 0;
              var parsed = JSON.parse(xhr.responseText);
              G[name] = parsed;
              DataManager.onLoad(parsed);
              if (rawLen > kLargeMapMinBytes) {
                for (var li = _largeMapLru.length - 1; li >= 0; li--) {
                  if (_largeMapLru[li].mapId === targetMapId) _largeMapLru.splice(li, 1);
                }
                _largeMapLru.push({ mapId: targetMapId, data: parsed });
                if (_largeMapLru.length > kLargeMapMaxEntries) _largeMapLru.shift();
              }
            }
          };
          xhr.onerror = this._mapLoader || function() {
            DataManager._errorUrl = DataManager._errorUrl || url;
          };
          G[name] = null;
          xhr.send();
          return;
        }
        return _DM_loadDataFile.apply(this, arguments);
      };
    }

    if (DataManager.loadMapData) {
      var _DM_loadMapData = DataManager.loadMapData;
      DataManager.loadMapData = function(mapId) {
        var mid = mapId | 0;
        DataManager._winterLoadingMapId = mid;
        if (W.fullRamMode && mid > 0) {
          for (var i = 0; i < _largeMapLru.length; i++) {
            if (_largeMapLru[i].mapId === mid) {
              var hit = _largeMapLru.splice(i, 1)[0];
              _largeMapLru.push(hit);
              G.$dataMap = hit.data;
              if (mid === 10 && G._winterPrewarmMap10HouseSlots) {
                G._winterPrewarmMap10HouseSlots();
              }
              W.tuneGc(false);
              return;
            }
          }
        }
        return _DM_loadMapData.apply(this, arguments);
      };
    }

    // Dynamic Map010 Ichinose-house MAP1/D_<slotVar>_*_0000 prewarm (CE0035..0047).
    // Full-RAM only; inspects only active non-zero slot variables so budget stays ~12-25 MiB.
    var _kMap10HouseSlots = [
      [141, 'Living_KotatsuUpperRightTall', 1], [142, 'Living_KotatsuUpperleftTall', 1],
      [143, 'Living_KotatsuLowerRightTall', 1], [144, 'Living_KotatsuLowerleftTall', 1],
      [145, 'Living_KitchensideTall', 1],       [146, 'Kitchen_stovesideTall', 1],
      [147, 'Kitchen_sinksideTall', 1],         [148, 'Kitchen_RangesideTall', 1],
      [150, '1FloorCorridor_KitchendoorTall', 1],[151, '1FloorCorridor_VaseFrontTall', 1],
      [152, '1FloorCorridor_LivingdoorTall', 1],[154, 'Largeroom_EndBetweenTall', 1],
      [155, 'Largeroom_RoomrightsideTall', 1],  [156, 'Largeroom_MiyukiEndUp', 0],
      [157, 'Largeroom_RoomFrontTall', 1],      [1412, 'Largeroom_JiEndTall', 1],
      [161, 'Entrance_EntranceFrontTall', 1],   [162, 'Entrance_MatUpTall', 1],
      [163, 'Entrance_CorridorFrontTall', 1],   [164, 'Entrance_CentralTall', 1],
      [165, 'Other2sideCorridor_OtherFrontTall', 1], [166, 'Other2sideCorridor_RoomT2FrontTall', 1],
      [167, '2FloorCorridor_YuiRoomFrontTall', 1],   [168, '2FloorCorridor_PaintingFrontTall', 1],
      [169, '2FloorCorridor_RionRoomFrontTall', 1],  [170, 'Yuiroom_TansFrontTall', 1],
      [171, 'Yuiroom_YuiEnd', 0],               [172, 'Yuiroom_CurtainfrontTall', 1],
      [173, 'Yuiroom_CushionTall', 1],          [174, 'Yuiroom_Entrance2FrontTall', 1],
      [175, 'Yuiroom_DeskFrontTall', 1],        [181, 'RionRoom_StorageFrontTall', 1],
      [182, 'RionRoom_ChairTall', 1],           [183, '莉音の部屋_中央服', 1],
      [184, 'RionRoom_DeskFrontTall', 1],       [185, 'RionRoom_Entrance2FrontTall', 1],
      [186, 'RionRoom_EndUp', 0],               [192, 'OtherTall', 1],
      [187, 'RoomT2_TabFrontTall', 1],          [188, 'RoomT2_Entrance2FrontTall', 1],
      [189, 'TabRoom_TabIn', 0],                [190, 'TabRoom_TabRightUp0', 0],
      [795, 'JapaneseStyleRoom_UpperLeftTall', 1],  [796, 'JapaneseStyleRoom_UpperRightTall', 1],
      [797, '和室_テーブル服', 1],                   [798, 'JapaneseStyleRoom_TableSideTall', 1],
      [799, 'JapaneseStyleRoom_LowerLeftTall', 1],  [800, 'JapaneseStyleRoom_TableDownTall', 1]
    ];
    var _map10SlotSeen = Object.create(null);
    G._winterPrewarmMap10HouseSlots = function() {
      if (!W.fullRamMode || typeof $gameVariables === 'undefined' || !$gameVariables) return;
      var queued = 0;
      for (var i = 0; i < _kMap10HouseSlots.length && queued < 48; i++) {
        var s = _kMap10HouseSlots[i];
        var hid = $gameVariables.value(s[0]) | 0;
        if (hid <= 0) continue;
        if (s[2]) {
          for (var cloth = 0; cloth <= 2 && queued < 48; cloth++) {
            var p = 'img/pictures/MAP1/D_' + hid + '_' + s[1] + cloth + '_0000.png';
            if (_map10SlotSeen[p]) continue;
            _map10SlotSeen[p] = true;
            if (W.vfsImageExists(p)) {
              W.imagePrefetch(p);
              queued++;
            }
          }
        } else {
          var p0 = 'img/pictures/MAP1/D_' + hid + '_' + s[1] + '_0000.png';
          if (_map10SlotSeen[p0]) continue;
          _map10SlotSeen[p0] = true;
          if (W.vfsImageExists(p0)) {
            W.imagePrefetch(p0);
            queued++;
          }
        }
      }
    };

    function _prefetchMapObject(mapObj, maxQueued) {
      if (!mapObj || typeof mapObj !== 'object') return;
      var seen = Object.create(null);
      var visitedCe = Object.create(null);
      var queued = 0;
      var cap = maxQueued || 320;

      function pushPath(relPath) {
        if (queued >= cap || !relPath || seen[relPath]) return;
        seen[relPath] = true;
        if (W.vfsImageExists(relPath)) {
          W.imagePrefetch(relPath);
          queued++;
        }
      }

      if (mapObj.parallaxName) pushPath('img/parallaxes/' + mapObj.parallaxName + '.png');
      if (typeof $dataTilesets !== 'undefined' && $dataTilesets && mapObj.tilesetId > 0) {
        var ts = $dataTilesets[mapObj.tilesetId];
        if (ts && Array.isArray(ts.tilesetNames)) {
          for (var ti = 0; ti < ts.tilesetNames.length; ti++) {
            if (ts.tilesetNames[ti]) pushPath('img/tilesets/' + ts.tilesetNames[ti] + '.png');
          }
        }
      }
      if (typeof mapObj.note === 'string' && mapObj.note.indexOf('MapFog') >= 0) {
        var fogRe = /<MapFog[^:>]*:([^>\s,]+)/g;
        var fm;
        while ((fm = fogRe.exec(mapObj.note)) !== null && queued < cap) {
          if (fm[1]) pushPath('img/fogs/' + fm[1] + '.png');
        }
      }

      function scanRouteList(rlist) {
        if (!Array.isArray(rlist)) return;
        for (var ri = 0; ri < rlist.length && queued < cap; ri++) {
          var rc = rlist[ri];
          if (rc && rc.code === 41 && rc.parameters && rc.parameters[0]) {
            pushPath('img/characters/' + rc.parameters[0] + '.png');
          }
        }
      }

      function scanCmdList(list, depth) {
        if (!Array.isArray(list) || queued >= cap) return;
        var pendingPaCells = 0;
        var pendingPaSeq = false;
        for (var i = 0; i < list.length && queued < cap; i++) {
          var cmd = list[i];
          if (!cmd) continue;
          var code = cmd.code;
          var p = cmd.parameters;
          if (!p) continue;
          if (code === 231) {
            var picName = p[1];
            if (picName) {
              pushPath(resolvePicturePath(picName));
              if (pendingPaSeq && pendingPaCells > 1) {
                var cellDigit = String(pendingPaCells).length;
                if (picName.length >= cellDigit) {
                  var prefix = picName.substr(0, picName.length - cellDigit);
                  var maxF = Math.min(pendingPaCells, 30);
                  for (var fi = 0; fi < maxF && queued < cap; fi++) {
                    var idxStr = String(fi);
                    while (idxStr.length < cellDigit) idxStr = '0' + idxStr;
                    var fpath = resolvePicturePath(prefix + idxStr);
                    if (fi > 0 && !W.vfsImageExists(fpath)) break;
                    pushPath(fpath);
                  }
                }
              }
            }
            pendingPaCells = 0;
            pendingPaSeq = false;
          } else if (code === 101) {
            if (p[0]) pushPath('img/faces/' + p[0] + '.png');
          } else if (code === 212) {
            var animId = p[1] | 0;
            if (animId > 0 && typeof $dataAnimations !== 'undefined' && $dataAnimations && $dataAnimations[animId]) {
              var an = $dataAnimations[animId];
              if (an.animation1Name) pushPath('img/animations/' + an.animation1Name + '.png');
              if (an.animation2Name) pushPath('img/animations/' + an.animation2Name + '.png');
            }
          } else if (code === 205) {
            if (p[1] && p[1].list) scanRouteList(p[1].list);
          } else if (code === 505) {
            if (p[0] && p[0].code === 41 && p[0].parameters && p[0].parameters[0]) {
              pushPath('img/characters/' + p[0].parameters[0] + '.png');
            }
          } else if (code === 117) {
            if (depth < 2 && typeof $dataCommonEvents !== 'undefined' && $dataCommonEvents) {
              var ceId = p[0] | 0;
              if (ceId > 0 && !visitedCe[ceId] && $dataCommonEvents[ceId]) {
                visitedCe[ceId] = true;
                scanCmdList($dataCommonEvents[ceId].list, depth + 1);
              }
            }
          } else if (code === 356 && typeof p[0] === 'string') {
            var rawCmd = p[0].trim();
            var toks = rawCmd.split(/\s+/);
            var kw = toks[0];
            if (kw === 'PA_INIT' || kw === 'ピクチャのアニメーション準備') {
              var nCells = parseInt(toks[1], 10) || 0;
              var dir = toks[3] || '';
              if (nCells > 1 && (dir === '連番' || dir === 'N')) {
                pendingPaCells = nCells;
                pendingPaSeq = true;
              } else {
                pendingPaCells = 0;
                pendingPaSeq = false;
              }
            } else if (kw === 'P_CALL_CE' || kw === 'P_CALL_SWITCH') {
              if (depth < 2 && kw === 'P_CALL_CE' && typeof $dataCommonEvents !== 'undefined' && $dataCommonEvents) {
                var pce = Math.abs(parseInt(toks[2], 10) || 0);
                if (pce > 0 && !visitedCe[pce] && $dataCommonEvents[pce]) {
                  visitedCe[pce] = true;
                  scanCmdList($dataCommonEvents[pce].list, depth + 1);
                }
              }
            } else if (kw === 'weather') {
              var wparts = rawCmd.split(':');
              if (wparts.length >= 7) {
                var wfile = wparts[6].trim();
                if (wfile) pushPath('img/weather/' + wfile + '.png');
              }
            } else if (kw === 'MapFog' && toks[2] === 'name' && toks[3]) {
              pushPath('img/fogs/' + toks[3] + '.png');
            } else if (kw === 'FOG' && toks[1]) {
              pushPath('img/fogs/' + toks[1] + '.png');
            } else if (kw === 'LAYERS' && toks.length >= 2) {
              for (var li = 1; li < toks.length && queued < cap; li++) {
                if (toks[li]) {
                  pushPath('img/parallaxes/' + toks[li] + '.png');
                  pushPath('img/pictures/' + toks[li] + '.png');
                }
              }
            } else if (kw === '指定位置にアニメーション表示' && toks[3]) {
              var aid2 = parseInt(toks[3], 10) || 0;
              if (aid2 > 0 && typeof $dataAnimations !== 'undefined' && $dataAnimations && $dataAnimations[aid2]) {
                var an2 = $dataAnimations[aid2];
                if (an2.animation1Name) pushPath('img/animations/' + an2.animation1Name + '.png');
                if (an2.animation2Name) pushPath('img/animations/' + an2.animation2Name + '.png');
              }
            }
          } else if ((code === 355 || code === 655) && typeof p[0] === 'string' && p[0].indexOf('pictures/') >= 0) {
            var nrx = /["'](pictures\/[^"'\\]+)["']/g;
            var nm;
            while ((nm = nrx.exec(p[0])) !== null && queued < cap) {
              pushPath('img/' + nm[1] + '.png');
            }
          }
        }
      }

      if (Array.isArray(mapObj.events)) {
        for (var ei = 1; ei < mapObj.events.length && queued < cap; ei++) {
          var ev = mapObj.events[ei];
          if (!ev || !Array.isArray(ev.pages)) continue;
          for (var pi = 0; pi < ev.pages.length && queued < cap; pi++) {
            var pg = ev.pages[pi];
            if (!pg) continue;
            if (pg.image && pg.image.characterName) {
              pushPath('img/characters/' + pg.image.characterName + '.png');
            }
            if (pg.list) scanCmdList(pg.list, 0);
          }
        }
      }
    }

    var _DM_onLoad_prewarm = DataManager.onLoad;
    DataManager._winterMap10RoomsPrewarmed = false;
    DataManager.onLoad = function(object) {
      _DM_onLoad_prewarm.apply(this, arguments);
      if (object === $dataCommonEvents) {
        W.tuneGc(false);
      }
      if (object === $dataMap) {
        var mid = DataManager._winterLoadingMapId ||
                  ((typeof $gameMap !== 'undefined' && $gameMap && $gameMap.mapId) ? $gameMap.mapId() : 0);
        if (W.fullRamMode) {
          _prefetchMapObject(object, 320);
          if (mid === 10) {
            if (!DataManager._winterMap10RoomsPrewarmed &&
                typeof $dataCommonEvents !== 'undefined' && $dataCommonEvents && $dataCommonEvents[124]) {
              // Prewarm core Map010 room backgrounds from CE0124 ('★MAP部屋読込★') asynchronously on Core 1
              // so clicking room navigation arrows hits Core 1 ready RGBA cache with zero sdec stutter!
              DataManager._winterMap10RoomsPrewarmed = true;
              var rlist = $dataCommonEvents[124].list;
              var rseen = Object.create(null);
              var rqueued = 0;
              for (var ri = 0; ri < rlist.length && rqueued < 128; ri++) {
                var rc = rlist[ri];
                if (rc && rc.code === 231 && rc.parameters && rc.parameters[1]) {
                  var rname = rc.parameters[1];
                  if (rseen[rname]) continue;
                  // Prioritize base room backgrounds (*_0000, S_*, Living_*, Kitchen_*, etc.) first
                  if (rname.indexOf('(SE)') >= 0) continue;
                  rseen[rname] = true;
                  var rpath = resolvePicturePath(rname);
                  if (W.vfsImageExists(rpath)) {
                    W.imagePrefetch(rpath);
                    rqueued++;
                  }
                }
              }
            }
            if (G._winterPrewarmMap10HouseSlots) G._winterPrewarmMap10HouseSlots();
          }
        }
        if (mid === 17 && !DataManager._winterTitlePrewarmed) {
          DataManager._winterTitlePrewarmed = true;
          var uiPaths = W.fullRamMode ? [
            'img/system/Window.png',
            'img/system/Window2.png',
            'img/system/Window3.png',
            'img/system/IconSet.png',
            'img/system/Balloon.png',
            'img/system/ButtonSet.png',
            'img/system/Damage.png',
            'img/system/GameOver.png',
            'img/system/Loading.png',
            'img/system/MadeWithMv.png',
            'img/system/Shadow1.png',
            'img/system/Shadow2.png',
            'img/system/States.png',
            'img/system/Weapons1.png',
            'img/system/Weapons2.png',
            'img/system/Weapons3.png',
            'img/system/pick_Background.png',
            'img/system/pick_Cursor.png',
            'img/system/pick_TileEmpty.png',
            'img/system/pick_TileUnknown.png',
            'img/pictures/map_Arrow(Down).png',
            'img/pictures/map_Arrow(Up).png',
            'img/pictures/map_Arrow(rightUp).png',
            'img/pictures/clock_0.png',
            'img/pictures/clock_02.png',
            'img/pictures/clock_03.png',
            'img/fogs/fog2.png',
            'img/pictures/fog2.png',
            'img/pictures/Time_Morning.png',
            'img/pictures/Time_Noon.png',
            'img/pictures/Time_Afternoon.png',
            'img/pictures/Time_Evening.png',
            'img/pictures/Time_Night.png',
            'img/pictures/Themaincharacter8_0000.png',
            'img/weather/Particles.png',
            'img/animations/Holy3.png',
            'img/animations/hukihuki.png',
            'img/animations/Flash.png',
            'img/animations/Hanime.png',
            'img/animations/Hit1.png',
            'img/animations/Recovery4.png',
            'img/animations/Absorb.png',
            'img/animations/ClawSpecial1.png',
            'img/animations/ClawSpecial2.png',
            'img/animations/Cure2.png',
            'img/animations/Explosion1.png',
            'img/animations/Explosion2.png',
            'img/animations/Gun1.png',
            'img/animations/HitPhoton.png',
            'img/animations/Recovery5.png',
            'img/animations/Slash.png',
            'img/animations/SlashSpecial1.png',
            'img/animations/Special3.png'
          ] : [
            // Strictly bounded Applet 24 MiB budget (~8.5 MiB total)
            'img/system/Window.png',
            'img/system/Window2.png',
            'img/system/IconSet.png',
            'img/system/Balloon.png',
            'img/pictures/map_Arrow(Down).png',
            'img/pictures/map_Arrow(Up).png',
            'img/pictures/map_Arrow(rightUp).png',
            'img/animations/Holy3.png',
            'img/animations/hukihuki.png'
          ];
          for (var ui = 0; ui < uiPaths.length; ui++) {
            if (W.vfsImageExists(uiPaths[ui])) W.imagePrefetch(uiPaths[ui]);
          }
          if (W.fullRamMode) {
            // Prewarm tiny opening map Map021 only; never redundantly JSON.parse 22 MiB Map010.json on Title.
            var earlyMaps = ['data/Map021.json'];
            for (var mi = 0; mi < earlyMaps.length; mi++) {
              var mr = W.vfsReadText(earlyMaps[mi]);
              if (mr && mr.ok && mr.text) {
                try {
                  _prefetchMapObject(JSON.parse(mr.text), 120);
                } catch (_e) {}
              }
            }
          }
        }
        W.tuneGc(false);
      }
    };
    if (typeof SceneManager !== 'undefined' && SceneManager.changeScene && !SceneManager._winterGcSceneHooked) {
      var _SM_changeScene_gc = SceneManager.changeScene;
      SceneManager.changeScene = function() {
        var changing = this.isSceneChanging() && !this.isCurrentSceneBusy();
        var r = _SM_changeScene_gc.apply(this, arguments);
        if (changing) {
          W.tuneGc(true);
        }
        return r;
      };
      SceneManager._winterGcSceneHooked = true;
    }
    DataManager._winterPrefetchHooked = true;
  }

  // 22. Full Save/Load CPU boost scope ('S') covering Bitmap.snap + JsonEx + LZString + I/O.
  if (G.__winterPluginsLoaded && typeof DataManager !== 'undefined' && !DataManager._winterSaveBoostHooked) {
    if (DataManager.saveGameWithoutRescue) {
      var _DM_saveGameWithoutRescue = DataManager.saveGameWithoutRescue;
      DataManager.saveGameWithoutRescue = function(savefileId) {
        try {
          W.boostScope(true, 'S');
          return _DM_saveGameWithoutRescue.apply(this, arguments);
        } finally {
          W.boostScope(false, 'S');
        }
      };
    }
    if (DataManager.loadGameWithoutRescue) {
      var _DM_loadGameWithoutRescue = DataManager.loadGameWithoutRescue;
      DataManager.loadGameWithoutRescue = function(savefileId) {
        try {
          W.boostScope(true, 'S');
          return _DM_loadGameWithoutRescue.apply(this, arguments);
        } finally {
          W.boostScope(false, 'S');
        }
      };
    }
    DataManager._winterSaveBoostHooked = true;
  }
})(globalThis);
)JS";

} // namespace

// ============================================================================
// Universal Opaque + Unoccluded Hit-Point Resolution (PictureCallCommon)
// ============================================================================

bool MvPixiBridge::is_pic_opaque_at(const PicHitGeom& g, float lx, float ly) noexcept {
    if (!g.valid) return false;
    // Match Graphics.pageToCanvasX/Y (`Math.round`) for exact TouchInput hit fidelity.
    const float rx = std::floor(lx + 0.5f);
    const float ry = std::floor(ly + 0.5f);
    if (rx < 0.0f || rx >= static_cast<float>(kMvLogicalW) ||
        ry < 0.0f || ry >= static_cast<float>(kMvLogicalH)) {
        return false;
    }
    if (!g.canvas) {
        return (rx >= g.rect.x && rx <= g.rect.x + g.rect.w &&
                ry >= g.rect.y && ry <= g.rect.y + g.rect.h);
    }
    const float det = g.ma * g.md - g.mc * g.mb;
    if (std::fabs(det) < 1e-6f) return false;
    const float dx = rx - g.mtx;
    const float dy = ry - g.mty;
    const float inv_det = 1.0f / det;
    const float sx = (g.md * dx - g.mc * dy) * inv_det;
    const float sy = (-g.mb * dx + g.ma * dy) * inv_det;
    const float px = sx + g.ax * g.fw + g.fx;
    const float py = sy + g.ay * g.fh + g.fy;
    if (px < g.fx || px >= g.fx + g.fw || py < g.fy || py >= g.fy + g.fh) {
        return false;
    }
    const int ix = static_cast<int>(std::floor(px));
    const int iy = static_cast<int>(std::floor(py));
    return g.canvas->get_alpha_pixel(ix, iy) > 0u;
}

bool MvPixiBridge::is_occluded_by_higher_z(std::span<const PicHitGeom> geoms,
                                           std::size_t self_geom_idx, float rx, float ry,
                                           bool is_hscene_couple_mode,
                                           int active_h_pic) noexcept {
    if (self_geom_idx >= geoms.size()) return false;
    const int self_pid = geoms[self_geom_idx].pic_id;
    const bool couple_active =
        is_hscene_couple_mode && active_h_pic >= 31 && active_h_pic <= 33;
    const bool self_is_couple =
        couple_active && (self_pid == active_h_pic || self_pid == 34);

    for (std::size_t m = self_geom_idx + 1u; m < geoms.size(); ++m) {
        const PicHitGeom& gm = geoms[m];
        if (!gm.valid) continue;
        if (self_is_couple && (gm.pic_id == active_h_pic || gm.pic_id == 34)) {
            continue;
        }
        // Conservative AABB reject (+1px margin) before inverse-transform + alpha lookup.
        if (rx < gm.rect.x - 1.0f || rx > gm.rect.x + gm.rect.w + 1.0f ||
            ry < gm.rect.y - 1.0f || ry > gm.rect.y + gm.rect.h + 1.0f) {
            continue;
        }
        if (is_pic_opaque_at(gm, rx, ry)) {
            return true;
        }
    }
    return false;
}

bool MvPixiBridge::find_opaque_click_on_pic(const PicHitGeom& g,
                                            std::span<const PicHitGeom> geoms,
                                            std::size_t self_geom_idx,
                                            bool is_hscene_couple_mode, int active_h_pic,
                                            float& out_x, float& out_y) noexcept {
    if (!g.valid) return false;

    const float raw_cx = g.rect.x + g.rect.w * 0.5f;
    const float raw_cy = g.rect.y + g.rect.h * 0.5f;
    const float ref_x = std::clamp(std::floor(raw_cx + 0.5f), 0.0f,
                                   static_cast<float>(kMvLogicalW - 1));
    const float ref_y = std::clamp(std::floor(raw_cy + 0.5f), 0.0f,
                                   static_cast<float>(kMvLogicalH - 1));

    auto is_occ = [&](float rx, float ry) noexcept -> bool {
        return is_occluded_by_higher_z(geoms, self_geom_idx, rx, ry,
                                       is_hscene_couple_mode, active_h_pic);
    };

    // Clamped rounded center check (covers edge-clamped narrow rects and merge_active_h_couple).
    if (is_pic_opaque_at(g, ref_x, ref_y) && !is_occ(ref_x, ref_y)) {
        out_x = ref_x;
        out_y = ref_y;
        return true;
    }

    bool found_unocc = false;
    bool found_unocc_interior = false;
    float best_unocc_d2 = 1e30f;
    float best_unocc_x = ref_x;
    float best_unocc_y = ref_y;

    bool found_occ = false;
    bool found_occ_interior = false;
    float best_occ_d2 = 1e30f;
    float best_occ_x = ref_x;
    float best_occ_y = ref_y;

    auto consider_candidate = [&](float rx, float ry, bool check_interior) noexcept {
        if (!is_pic_opaque_at(g, rx, ry)) return;
        const bool occ = is_occ(rx, ry);
        const float dx = rx - ref_x;
        const float dy = ry - ref_y;
        const float d2 = dx * dx + dy * dy;
        if (!occ) {
            const bool interior =
                check_interior &&
                is_pic_opaque_at(g, rx - 1.0f, ry) && !is_occ(rx - 1.0f, ry) &&
                is_pic_opaque_at(g, rx + 1.0f, ry) && !is_occ(rx + 1.0f, ry) &&
                is_pic_opaque_at(g, rx, ry - 1.0f) && !is_occ(rx, ry - 1.0f) &&
                is_pic_opaque_at(g, rx, ry + 1.0f) && !is_occ(rx, ry + 1.0f);
            if (!found_unocc || (interior && !found_unocc_interior) ||
                (interior == found_unocc_interior && d2 < best_unocc_d2)) {
                found_unocc = true;
                found_unocc_interior = interior;
                best_unocc_d2 = d2;
                best_unocc_x = rx;
                best_unocc_y = ry;
            }
        } else if (!found_unocc) {
            const bool interior =
                check_interior &&
                is_pic_opaque_at(g, rx - 1.0f, ry) &&
                is_pic_opaque_at(g, rx + 1.0f, ry) &&
                is_pic_opaque_at(g, rx, ry - 1.0f) &&
                is_pic_opaque_at(g, rx, ry + 1.0f);
            if (!found_occ || (interior && !found_occ_interior) ||
                (interior == found_occ_interior && d2 < best_occ_d2)) {
                found_occ = true;
                found_occ_interior = interior;
                best_occ_d2 = d2;
                best_occ_x = rx;
                best_occ_y = ry;
            }
        }
    };

    if (is_pic_opaque_at(g, ref_x, ref_y)) {
        consider_candidate(ref_x, ref_y, /*check_interior=*/true);
    }

    // 1. 9x9 grid inside clamped g.rect ([0, 744] x [0, 399])
    constexpr int kGridN = 9;
    for (int gy = 1; gy <= kGridN; ++gy) {
        const float ty = static_cast<float>(gy) / static_cast<float>(kGridN + 1);
        const float ly = g.rect.y + g.rect.h * ty;
        const float ry = std::clamp(std::floor(ly + 0.5f), 0.0f,
                                    static_cast<float>(kMvLogicalH - 1));
        for (int gx = 1; gx <= kGridN; ++gx) {
            const float tx = static_cast<float>(gx) / static_cast<float>(kGridN + 1);
            const float lx = g.rect.x + g.rect.w * tx;
            const float rx = std::clamp(std::floor(lx + 0.5f), 0.0f,
                                        static_cast<float>(kMvLogicalW - 1));
            consider_candidate(rx, ry, /*check_interior=*/true);
        }
    }
    if (found_unocc) {
        out_x = best_unocc_x;
        out_y = best_unocc_y;
        return true;
    }

    // 2. Fallback: 32x32 scan over visible non_empty_bounds() mapped to screen & clamped to [0,744]x[0,399]
    if (g.canvas) {
        const MvDirtyRect nb = g.canvas->non_empty_bounds();
        const int sx0 = std::max(0, static_cast<int>(std::floor(g.fx)));
        const int sy0 = std::max(0, static_cast<int>(std::floor(g.fy)));
        const int sx1 = std::min(g.canvas->width(), static_cast<int>(std::ceil(g.fx + g.fw)));
        const int sy1 = std::min(g.canvas->height(), static_cast<int>(std::ceil(g.fy + g.fh)));
        int x0 = sx0;
        int y0 = sy0;
        int x1 = sx1;
        int y1 = sy1;
        if (!nb.empty()) {
            const int nx0 = std::max(sx0, nb.x);
            const int ny0 = std::max(sy0, nb.y);
            const int nx1 = std::min(sx1, nb.x + nb.w);
            const int ny1 = std::min(sy1, nb.y + nb.h);
            if (nx1 > nx0 && ny1 > ny0) {
                x0 = nx0;
                y0 = ny0;
                x1 = nx1;
                y1 = ny1;
            }
        }
        // Intersect scan bounds with inverse-projected onscreen g.rect so scrolled/tall sprites
        // concentrate all 32x32 samples inside the visible onscreen area.
        const float det = g.ma * g.md - g.mc * g.mb;
        if (std::fabs(det) >= 1e-6f && x1 > x0 && y1 > y0) {
            const float inv_det = 1.0f / det;
            const float rxs[2] = {g.rect.x, g.rect.x + g.rect.w};
            const float rys[2] = {g.rect.y, g.rect.y + g.rect.h};
            float bmin_x = 1e30f;
            float bmin_y = 1e30f;
            float bmax_x = -1e30f;
            float bmax_y = -1e30f;
            for (float cx_i : rxs) {
                for (float cy_i : rys) {
                    const float dx = cx_i - g.mtx;
                    const float dy = cy_i - g.mty;
                    const float px = (g.md * dx - g.mc * dy) * inv_det + g.ax * g.fw + g.fx;
                    const float py = (-g.mb * dx + g.ma * dy) * inv_det + g.ay * g.fh + g.fy;
                    bmin_x = std::min(bmin_x, px);
                    bmin_y = std::min(bmin_y, py);
                    bmax_x = std::max(bmax_x, px);
                    bmax_y = std::max(bmax_y, py);
                }
            }
            const int vx0 = std::max(x0, static_cast<int>(std::floor(bmin_x)) - 1);
            const int vy0 = std::max(y0, static_cast<int>(std::floor(bmin_y)) - 1);
            const int vx1 = std::min(x1, static_cast<int>(std::ceil(bmax_x)) + 1);
            const int vy1 = std::min(y1, static_cast<int>(std::ceil(bmax_y)) + 1);
            if (vx1 > vx0 && vy1 > vy0) {
                x0 = vx0;
                y0 = vy0;
                x1 = vx1;
                y1 = vy1;
            }
        }
        if (x1 > x0 && y1 > y0) {
            const int span_x = x1 - x0;
            const int span_y = y1 - y0;
            const int nx = std::min(span_x, 33);
            const int ny = std::min(span_y, 33);
            for (int iy = 0; iy < ny; ++iy) {
                const int py = (ny == 1) ? y0 : (y0 + (iy * (span_y - 1)) / (ny - 1));
                for (int ix = 0; ix < nx; ++ix) {
                    const int px = (nx == 1) ? x0 : (x0 + (ix * (span_x - 1)) / (nx - 1));
                    if (g.canvas->get_alpha_pixel(px, py) == 0u) continue;
                    const float sx = -g.ax * g.fw + (static_cast<float>(px) + 0.5f - g.fx);
                    const float sy = -g.ay * g.fh + (static_cast<float>(py) + 0.5f - g.fy);
                    const float lx = g.ma * sx + g.mc * sy + g.mtx;
                    const float ly = g.mb * sx + g.md * sy + g.mty;
                    if (lx < -1.0f || lx > static_cast<float>(kMvLogicalW) ||
                        ly < -1.0f || ly > static_cast<float>(kMvLogicalH)) {
                        continue;
                    }
                    const float cands[4][2] = {
                        {std::floor(lx), std::floor(ly)},
                        {std::ceil(lx), std::floor(ly)},
                        {std::floor(lx), std::ceil(ly)},
                        {std::ceil(lx), std::ceil(ly)},
                    };
                    for (const auto& c : cands) {
                        if (c[0] < 0.0f || c[0] >= static_cast<float>(kMvLogicalW) ||
                            c[1] < 0.0f || c[1] >= static_cast<float>(kMvLogicalH)) {
                            continue;
                        }
                        consider_candidate(c[0], c[1], /*check_interior=*/false);
                    }
                }
            }
        }
    } else {
        // Canvasless synthetic fallback: scan 17x17 including boundary pixels of clamped g.rect.
        constexpr int kEdgeN = 16;
        for (int gy = 0; gy <= kEdgeN; ++gy) {
            const float ty = static_cast<float>(gy) / static_cast<float>(kEdgeN);
            const float ly = g.rect.y + g.rect.h * ty;
            const float ry = std::clamp(std::floor(ly + 0.5f), 0.0f,
                                        static_cast<float>(kMvLogicalH - 1));
            for (int gx = 0; gx <= kEdgeN; ++gx) {
                const float tx = static_cast<float>(gx) / static_cast<float>(kEdgeN);
                const float lx = g.rect.x + g.rect.w * tx;
                const float rx = std::clamp(std::floor(lx + 0.5f), 0.0f,
                                            static_cast<float>(kMvLogicalW - 1));
                consider_candidate(rx, ry, /*check_interior=*/false);
            }
        }
    }

    if (found_unocc) {
        out_x = best_unocc_x;
        out_y = best_unocc_y;
        return true;
    }
    if (found_occ) {
        out_x = best_occ_x;
        out_y = best_occ_y;
        return true;
    }
    return false;
}

void MvPixiBridge::resolve_all_pcc_hit_points(std::vector<MvInteractiveTarget>& targets,
                                              std::span<const PicHitGeom> geoms,
                                              bool is_hscene_couple_mode,
                                              int active_h_pic) noexcept {
    for (std::size_t k = 0u; k < geoms.size(); ++k) {
        const PicHitGeom& g = geoms[k];
        if (!g.valid || g.target_idx >= targets.size()) continue;
        MvInteractiveTarget& t = targets[g.target_idx];
        const float raw_cx = t.rect.x + t.rect.w * 0.5f;
        const float raw_cy = t.rect.y + t.rect.h * 0.5f;
        const float rx = std::floor(raw_cx + 0.5f);
        const float ry = std::floor(raw_cy + 0.5f);

        // Fast path (~15 ns/target): rounded geometric center is in-bounds, opaque on g[k],
        // and not occluded by any higher-z PCC picture.
        if (is_pic_opaque_at(g, raw_cx, raw_cy) &&
            !is_occluded_by_higher_z(geoms, k, rx, ry, is_hscene_couple_mode, active_h_pic)) {
            t.has_custom_click = false;
            t.click_x = 0.0f;
            t.click_y = 0.0f;
            continue;
        }

        float out_x = 0.0f;
        float out_y = 0.0f;
        if (find_opaque_click_on_pic(g, geoms, k, is_hscene_couple_mode, active_h_pic,
                                     out_x, out_y)) {
            t.has_custom_click = true;
            t.click_x = out_x;
            t.click_y = out_y;
        }
    }
}

void MvPixiBridge::merge_active_h_couple(MvUiInputState& out_state, int active_h_pic,
                                         std::span<const PicHitGeom> geoms,
                                         const std::array<int, 4>& couple_geom_idx) {
    int hero_idx = -1;
    int protag_idx = -1;
    for (int i = 0; i < static_cast<int>(out_state.targets.size()); ++i) {
        const int id = out_state.targets[static_cast<std::size_t>(i)].id;
        if (active_h_pic >= 31 && active_h_pic <= 33 && id == active_h_pic) {
            hero_idx = i;
        } else if (id == 34) {
            protag_idx = i;
        }
    }

    if (hero_idx >= 0 && protag_idx >= 0) {
        const MvInteractiveTarget hero_t = out_state.targets[static_cast<std::size_t>(hero_idx)];
        const MvInteractiveTarget protag_t =
            out_state.targets[static_cast<std::size_t>(protag_idx)];
        const float ux0 = std::min(hero_t.rect.x, protag_t.rect.x);
        const float uy0 = std::min(hero_t.rect.y, protag_t.rect.y);
        const float ux1 =
            std::max(hero_t.rect.x + hero_t.rect.w, protag_t.rect.x + protag_t.rect.w);
        const float uy1 =
            std::max(hero_t.rect.y + hero_t.rect.h, protag_t.rect.y + protag_t.rect.h);
        const rhi::RectF union_rc{ux0, uy0, ux1 - ux0, uy1 - uy0};
        const float ucx = union_rc.x + union_rc.w * 0.5f;
        const float ucy = union_rc.y + union_rc.h * 0.5f;
        const float urx = std::floor(ucx + 0.5f);
        const float ury = std::floor(ucy + 0.5f);

        const bool hero_ok = hero_t.has_click || !protag_t.has_click;
        const bool protag_ok = protag_t.has_click || !hero_t.has_click;
        const int hero_gidx = couple_geom_idx[static_cast<std::size_t>(active_h_pic - 31)];
        const int protag_gidx = couple_geom_idx[3u];
        const bool has_hero_g =
            (hero_gidx >= 0 && static_cast<std::size_t>(hero_gidx) < geoms.size());
        const bool has_protag_g =
            (protag_gidx >= 0 && static_cast<std::size_t>(protag_gidx) < geoms.size());

        const bool hero_center_hits =
            hero_ok && has_hero_g &&
            is_pic_opaque_at(geoms[static_cast<std::size_t>(hero_gidx)], ucx, ucy) &&
            !is_occluded_by_higher_z(geoms, static_cast<std::size_t>(hero_gidx), urx, ury,
                                     true, active_h_pic);
        const bool protag_center_hits =
            protag_ok && has_protag_g &&
            is_pic_opaque_at(geoms[static_cast<std::size_t>(protag_gidx)], ucx, ucy) &&
            !is_occluded_by_higher_z(geoms, static_cast<std::size_t>(protag_gidx), urx, ury,
                                     true, active_h_pic);
        const bool center_hits = hero_center_hits || protag_center_hits;

        MvInteractiveTarget merged = hero_t;
        merged.rect = union_rc;
        merged.has_click = hero_t.has_click || protag_t.has_click;
        merged.has_hover = hero_t.has_hover || protag_t.has_hover;
        merged.has_right_click = hero_t.has_right_click || protag_t.has_right_click;
        merged.has_custom_click = false;
        merged.click_x = 0.0f;
        merged.click_y = 0.0f;
        if (!center_hits) {
            float cx = 0.0f;
            float cy = 0.0f;
            bool found = false;
            if (hero_ok && has_hero_g) {
                found = find_opaque_click_on_pic(
                    geoms[static_cast<std::size_t>(hero_gidx)], geoms,
                    static_cast<std::size_t>(hero_gidx), true, active_h_pic, cx, cy);
            }
            if (!found && protag_ok && has_protag_g) {
                found = find_opaque_click_on_pic(
                    geoms[static_cast<std::size_t>(protag_gidx)], geoms,
                    static_cast<std::size_t>(protag_gidx), true, active_h_pic, cx, cy);
            }
            if (!found) {
                const rhi::RectF& fb = hero_ok ? hero_t.rect : protag_t.rect;
                cx = std::clamp(std::floor(fb.x + fb.w * 0.5f + 0.5f), 0.0f,
                                static_cast<float>(kMvLogicalW - 1));
                cy = std::clamp(std::floor(fb.y + fb.h * 0.5f + 0.5f), 0.0f,
                                static_cast<float>(kMvLogicalH - 1));
                found = true;
            }
            if (found) {
                merged.has_custom_click = true;
                merged.click_x = cx;
                merged.click_y = cy;
            }
        }
        out_state.targets[static_cast<std::size_t>(hero_idx)] = merged;
        out_state.targets.erase(out_state.targets.begin() + protag_idx);
        out_state.active_couple_target_id = active_h_pic;
    } else if (hero_idx >= 0 || protag_idx >= 0) {
        // Hit point already resolved (opaque + unoccluded) by resolve_all_pcc_hit_points().
        const int only_id = (hero_idx >= 0) ? active_h_pic : 34;
        out_state.active_couple_target_id = only_id;
    }
}

// ============================================================================
// MvInternedAtoms
// ============================================================================

#define WINTER_ATOM_LIST(X)               \
    X(worldTransform, "worldTransform")   \
    X(a, "a")                             \
    X(b, "b")                             \
    X(c, "c")                             \
    X(d, "d")                             \
    X(tx, "tx")                           \
    X(ty, "ty")                           \
    X(visible, "visible")                 \
    X(renderable, "renderable")           \
    X(worldAlpha, "worldAlpha")           \
    X(children, "children")               \
    X(length, "length")                   \
    X(_winterKind, "_winterKind")         \
    X(_winterKindId, "_winterKindId")     \
    X(_winterSampler, "_winterSampler")   \
    X(_winterPicUrlFlags, "_winterPicUrlFlags") \
    X(_winterActiveCh, "_winterActiveCh") \
    X(_hasToneOrBlend, "_hasToneOrBlend") \
    X(_isWindow, "_isWindow")             \
    X(openness, "openness")               \
    X(x, "x")                             \
    X(y, "y")                             \
    X(width, "width")                     \
    X(height, "height")                   \
    X(_width, "_width")                   \
    X(_height, "_height")                 \
    X(filters, "filters")                 \
    X(enabled, "enabled")                 \
    X(isVoid, "isVoid")                   \
    X(matrix, "matrix")                   \
    X(alpha, "alpha")                     \
    X(blendMode, "blendMode")             \
    X(tint, "tint")                       \
    X(anchor, "anchor")                   \
    X(texture, "texture")                 \
    X(frame, "frame")                     \
    X(baseTexture, "baseTexture")         \
    X(_baseTexture, "_baseTexture")       \
    X(source, "source")                   \
    X(_surf, "_surf")                     \
    X(_bitmap, "_bitmap")                 \
    X(_url, "_url")                       \
    X(_character, "_character")           \
    X(_pictureId, "_pictureId")           \
    X(scaleMode, "scaleMode")             \
    X(_colorTone, "_colorTone")           \
    X(_blendColor, "_blendColor")         \
    X(tilePosition, "tilePosition")       \
    X(tileScale, "tileScale")             \
    X(_rects, "_rects")                   \
    X(w, "w")                             \
    X(h, "h")                             \
    X(color, "color")                     \
    X(updateTransform, "updateTransform") \
    X(tilemap, "tilemap")                 \
    X(_winterTileZ, "_winterTileZ")       \
    X(_tileWidth, "_tileWidth")           \
    X(_tileHeight, "_tileHeight")         \
    X(_mapWidth, "_mapWidth")             \
    X(_mapHeight, "_mapHeight")           \
    X(animationFrame, "animationFrame")   \
    X(horizontalWrap, "horizontalWrap")   \
    X(verticalWrap, "verticalWrap")       \
    X(origin, "origin")                   \
    X(bitmaps, "bitmaps")                 \
    X(_mapData, "_mapData")               \
    X(flags, "flags")                     \
    X(SceneManager, "SceneManager")       \
    X(_scene, "_scene")                   \
    X(_nextScene, "_nextScene")           \
    X(_sceneStarted, "_sceneStarted")     \
    X(constructor, "constructor")         \
    X(name, "name")                       \
    X(_windowLayer, "_windowLayer")       \
    X(_eventSelectorWindow, "_eventSelectorWindow") \
    X(_messageWindow, "_messageWindow")   \
    X(_messageExWindows, "_messageExWindows") \
    X(_gameMessage, "_gameMessage")       \
    X(_hideByMessageWindowHidden, "_hideByMessageWindowHidden") \
    X(_winterAmbientBubble, "_winterAmbientBubble") \
    X(_winterFromHover, "_winterFromHover") \
    X(__winterMapInterpFromHover, "__winterMapInterpFromHover") \
    X(__winterHotspotGen, "__winterHotspotGen") \
    X(_permissionClose, "_permissionClose") \
    X(_lastText, "_lastText")             \
    X(_texts, "_texts")                   \
    X(_choices, "_choices")               \
    X(_numInputVariableId, "_numInputVariableId") \
    X(_itemChoiceVariableId, "_itemChoiceVariableId") \
    X(_canMovePlayer, "_canMovePlayer")   \
    X(_interpreter, "_interpreter")       \
    X(_childInterpreter, "_childInterpreter") \
    X(_eventId, "_eventId")               \
    X(_list, "_list")                     \
    X(_winterCeId, "_winterCeId")         \
    X(_spriteset, "_spriteset")           \
    X(_pictureContainer, "_pictureContainer") \
    X(_mapHpGaugeWindow, "_mapHpGaugeWindow") \
    X(_opening, "_opening")               \
    X(_gaugeVisible, "_gaugeVisible")     \
    X(_visibleMapHpGauge, "_visibleMapHpGauge") \
    X(_visibleMapHpGauges, "_visibleMapHpGauges") \
    X(_tone, "_tone")                     \
    X(_toneDuration, "_toneDuration")     \
    X(active, "active")                   \
    X(opacity, "opacity")                 \
    X(maxItems, "maxItems")               \
    X(_index, "_index")                   \
    X(gameMessage, "$gameMessage")        \
    X(gameMessageEx, "$gameMessageEx")    \
    X(gameSwitches, "$gameSwitches")      \
    X(gameVariables, "$gameVariables")    \
    X(gameScreen, "$gameScreen")          \
    X(gameMap, "$gameMap")                \
    X(gamePlayer, "$gamePlayer")          \
    X(_transferring, "_transferring")     \
    X(dataMap, "$dataMap")                \
    X(gameParty, "$gameParty")            \
    X(gameSystem, "$gameSystem")          \
    X(_items, "_items")                   \
    X(isBusy, "isBusy")                   \
    X(isEmwBusy, "isEmwBusy")             \
    X(isChoice, "isChoice")               \
    X(isNumberInput, "isNumberInput")     \
    X(isItemChoice, "isItemChoice")       \
    X(isEventRunning, "isEventRunning")   \
    X(isAnyEventStarting, "isAnyEventStarting") \
    X(_brightness, "_brightness")         \
    X(_fadeDuration, "_fadeDuration")     \
    X(windows, "windows")                 \
    X(_data, "_data")                     \
    X(_pictureCidArray, "_pictureCidArray") \
    X(_pictureDidArray, "_pictureDidArray") \
    X(_pictures, "_pictures")             \
    X(_opacity, "_opacity")               \
    X(_isDragging, "_isDragging")         \
    X(dRestriction, "dRestriction")       \
    X(_mapId, "_mapId")                   \
    X(_commonEvents, "_commonEvents")     \
    X(_commonEventId, "_commonEventId")   \
    X(_events, "_events")                 \
    X(_pageIndex, "_pageIndex")           \
    X(_erased, "_erased")                 \
    X(_trigger, "_trigger")               \
    X(event, "event")                     \
    X(pages, "pages")                     \
    X(page, "page")                       \
    X(trigger, "trigger")                 \
    X(list, "list")                       \
    X(code, "code")                       \
    X(indent, "indent")                   \
    X(parameters, "parameters")

void MvInternedAtoms::intern(JSContext* ctx) noexcept {
    if (!ctx) return;
#define WINTER_INTERN_ATOM(field, literal) field = JS_NewAtom(ctx, literal);
    WINTER_ATOM_LIST(WINTER_INTERN_ATOM)
#undef WINTER_INTERN_ATOM
}

void MvInternedAtoms::free(JSContext* ctx) noexcept {
    if (!ctx) return;
#define WINTER_FREE_ATOM(field, literal)       \
    if (field != JS_ATOM_NULL) {               \
        JS_FreeAtom(ctx, field);               \
        field = JS_ATOM_NULL;                  \
    }
    WINTER_ATOM_LIST(WINTER_FREE_ATOM)
#undef WINTER_FREE_ATOM
}

// ============================================================================
// MvPixiBridge lifecycle
// ============================================================================

MvPixiBridge::MvPixiBridge() = default;

MvPixiBridge::~MvPixiBridge() { shutdown(); }

MvPixiBridge* MvPixiBridge::from_ctx(JSContext* ctx) noexcept {
    return ctx ? static_cast<MvPixiBridge*>(JS_GetContextOpaque(ctx)) : nullptr;
}

void MvPixiBridge::canvas_finalizer(JSRuntime* rt, JSValue val) {
    auto* self = static_cast<MvPixiBridge*>(JS_GetRuntimeOpaque(rt));
    if (!self) return;
    auto* box = static_cast<SurfaceBox*>(JS_GetOpaque(val, self->surface_class_id_));
    if (!box) return;
    if (box->bridge) box->bridge->destroy_surface(box->id);
    delete box;
}

void MvPixiBridge::audio_finalizer(JSRuntime* rt, JSValue val) {
    auto* self = static_cast<MvPixiBridge*>(JS_GetRuntimeOpaque(rt));
    if (!self) return;
    auto* box = static_cast<AudioBox*>(JS_GetOpaque(val, self->audio_class_id_));
    if (!box) return;
    if (box->handle != 0u && box->bridge) {
        const AudioHandle h = box->handle;
        box->handle = 0u;
        box->bridge->unregister_audio_listener(h);
        if (box->bridge->audio_) box->bridge->audio_->destroy_voice(h);
    }
    delete box;
}

bool MvPixiBridge::init(const MvBridgeConfig& cfg, std::string& err) {
    shutdown();
    err.clear();
    if (!cfg.vfs) {
        err = "MvPixiBridge: null VFS";
        return false;
    }
    vfs_ = cfg.vfs;
    audio_ = cfg.audio;
    save_ = cfg.save;
    input_form_ = cfg.input_form;
    text_transform_ = cfg.text_transform;
    boost_scope_cb_ = cfg.boost_scope_cb;
    gc_start_us_ = 0u;
    gc_in_progress_ = false;
    base_epoch_ms_ = cfg.initial_epoch_ms;
    full_ram_mode_ = cfg.full_ram_mode;
    frame_epoch_ = 1u;
    rendered_stage_this_frame_ = false;
    pcc_invalid_switch_id_ = 7;
    next_async_decode_id_ = 1u;
    now_ms_ = 0.0;
    next_timer_id_ = 1u;
    next_surface_id_ = 1u;
    destroyed_surfaces_.clear();
    js_error_count_ = 0u;
    missing_asset_count_ = 0u;
    known_missing_asset_count_ = 0u;
    last_error_.clear();
    loaded_scripts_.clear();
    tilemap_cache_.clear();
    hotspot_cache_map_id_ = -1;
    parallel_capable_event_indices_.clear();
    hotspot_cache_.clear();
    sec5_cache_map_id_ = -1;
    sec5_cache_gen_ = -1;
    sec5_cached_raw_targets_.clear();
    pic_hit_geoms_.clear();
    last_prewarmed_tachi_.clear();
    full_ram_prewarmed_tachi_.clear();
    last_gc_live_bytes_ = 0u;
    js_malloc_tracker_.live_bytes = 0u;
    event_had_modal_ = false;
    event_modal_map_id_ = -1;
    last_step_perf_ = MvStepPerfStats{};
    fast_current_map_id_ = 0;
    fast_current_scene_name_[0] = '\0';

    // 0. Start dedicated Core 1 image decode worker (bounded LRU ready cache: 512 MiB Full-RAM / 24 MiB Applet).
    (void)decode_worker_.start(vfs_, full_ram_mode_);

    // 1. Initialize shared FreeType font registry & eagerly load all 5 Winter Memories fonts
    //    with alias sharing (`LOLITA` -> `GameFont`, `emoir-kaku` -> `kaku`, zero RAM duplication).
    fonts_ = std::make_unique<MvFontRegistry>();
    if (!fonts_->init(cfg.cjk_fallback_fonts, cfg.nintendo_ext_font)) {
        err = "MvPixiBridge: MvFontRegistry::init failed";
        shutdown();
        return false;
    }
    (void)fonts_->register_standard_vfs_fonts(*vfs_);

    // 2. Create QuickJS-ng runtime & context via JS_NewRuntime3 (explicit entropy + O(1) tracked
    //    allocator using real `malloc_usable_size`; Core 0 exclusive, bounded stack & heap).
    js_entry_depth_ = 0u;
    JSRuntimeOptions qjs_opts{};
    qjs_opts.version = JS_RUNTIME_OPTIONS_VERSION;
    qjs_opts.malloc_functions = &kTrackedMallocFuncs;
    qjs_opts.malloc_opaque = &js_malloc_tracker_.live_bytes;
#ifdef __SWITCH__
    qjs_opts.random_bytes = &qjs_switch_random_bytes;
#else
    qjs_opts.random_bytes = &qjs_host_random_bytes;
#endif
    rt_ = JS_NewRuntime3(&qjs_opts);
    if (!rt_) {
        err = "MvPixiBridge: JS_NewRuntime3 failed";
        shutdown();
        return false;
    }
    JS_SetMaxStackSize(rt_, cfg.js_stack_limit_bytes);
    if (cfg.js_memory_limit_bytes > 0u) {
        JS_SetMemoryLimit(rt_, cfg.js_memory_limit_bytes);
    }
    JS_SetGCThreshold(rt_, full_ram_mode_ ? (256u * 1024u * 1024u) : (64u * 1024u * 1024u));
    JS_SetRuntimeOpaque(rt_, this);
    JS_SetGCHook(rt_, &MvPixiBridge::qjs_gc_hook, this);

    surface_class_id_ = 0u;
    JS_NewClassID(rt_, &surface_class_id_);
    JSClassDef cdef{};
    cdef.class_name = "WinterSurface";
    cdef.finalizer = &MvPixiBridge::canvas_finalizer;
    if (JS_NewClass(rt_, surface_class_id_, &cdef) < 0) {
        err = "MvPixiBridge: JS_NewClass failed";
        shutdown();
        return false;
    }

    audio_class_id_ = 0u;
    JS_NewClassID(rt_, &audio_class_id_);
    JSClassDef adef{};
    adef.class_name = "WinterAudio";
    adef.finalizer = &MvPixiBridge::audio_finalizer;
    if (JS_NewClass(rt_, audio_class_id_, &adef) < 0) {
        err = "MvPixiBridge: JS_NewClass(WinterAudio) failed";
        shutdown();
        return false;
    }

    ctx_ = JS_NewContext(rt_);
    if (!ctx_) {
        err = "MvPixiBridge: JS_NewContext failed";
        shutdown();
        return false;
    }
    JS_SetContextOpaque(ctx_, this);
    atoms_.intern(ctx_);

    // 3. Register native `__winter` object and evaluate DOM + PIXI v4 bootstrap shims.
    register_native_bindings(ctx_, this);
    if (!eval_code(kDomShimJs, "<winter:dom_shim>", err)) {
        shutdown();
        return false;
    }
    if (!eval_code(kPixiShimJs, "<winter:pixi_shim>", err)) {
        shutdown();
        return false;
    }
    return true;
}

void MvPixiBridge::clear_timers_and_refs() {
    if (!ctx_) return;
    if (!JS_IsUndefined(last_stage_)) {
        JSValue st = last_stage_;
        last_stage_ = JS_UNDEFINED;
        JS_FreeValue(ctx_, st);
    }
    rendered_stage_this_frame_ = false;
    auto local_decodes = std::move(pending_async_decodes_);
    pending_async_decodes_.clear();
    for (auto& kv : local_decodes) {
        if (!JS_IsUndefined(kv.second.on_done)) JS_FreeValue(ctx_, kv.second.on_done);
    }
    auto local_timers = std::move(timers_);
    timers_.clear();
    for (auto& t : local_timers) {
        if (!JS_IsUndefined(t.fn)) JS_FreeValue(ctx_, t.fn);
    }
    auto local_rafs = std::move(rafs_);
    rafs_.clear();
    for (auto& r : local_rafs) {
        if (!JS_IsUndefined(r.fn)) JS_FreeValue(ctx_, r.fn);
    }
    // Detach audio_objs_ BEFORE freeing JSValues so audio_finalizer -> unregister_audio_listener
    // cannot re-entrantly double-free or mutate audio_objs_ while iterating!
    auto local_audio = std::move(audio_objs_);
    audio_objs_.clear();
    for (auto& kv : local_audio) {
        if (!JS_IsUndefined(kv.second)) JS_FreeValue(ctx_, kv.second);
    }
    atoms_.free(ctx_);
}

void MvPixiBridge::shutdown() {
    // Deterministically join Core 1 worker BEFORE unmounting/clearing vfs_ or surfaces_.
    decode_worker_.shutdown();
    clear_timers_and_refs();
    if (ctx_) {
        JS_FreeContext(ctx_);
        ctx_ = nullptr;
    }
    if (rt_) {
        JS_SetGCHook(rt_, nullptr, nullptr);
        JS_FreeRuntime(rt_);
        rt_ = nullptr;
    }
    boost_scope_cb_ = {};
    gc_start_us_ = 0u;
    gc_in_progress_ = false;
    surfaces_.clear();
    destroyed_surfaces_.clear();
    tilemap_cache_.clear();
    hotspot_cache_map_id_ = -1;
    parallel_capable_event_indices_.clear();
    hotspot_cache_.clear();
    sec5_cache_map_id_ = -1;
    sec5_cache_gen_ = -1;
    sec5_cached_raw_targets_.clear();
    pic_hit_geoms_.clear();
    last_prewarmed_tachi_.clear();
    full_ram_prewarmed_tachi_.clear();
    last_gc_live_bytes_ = 0u;
    js_malloc_tracker_.live_bytes = 0u;
    event_had_modal_ = false;
    event_modal_map_id_ = -1;
    last_step_perf_ = MvStepPerfStats{};
    fast_current_map_id_ = 0;
    fast_current_scene_name_[0] = '\0';
    if (fonts_) {
        fonts_->shutdown();
        fonts_.reset();
    }
    vfs_ = nullptr;
    audio_ = nullptr;
    save_ = nullptr;
    input_form_ = nullptr;
    surface_class_id_ = 0u;
    audio_class_id_ = 0u;
    js_entry_depth_ = 0u;
}

bool MvPixiBridge::load_font_from_vfs(std::string_view family, std::string_view url) {
    if (!vfs_ || !fonts_) return false;
    std::vector<std::uint8_t> bytes;
    std::string ferr;
    if (!vfs_->read_file(url, bytes, ferr)) {
        fonts_->register_missing_font_fallback(family, true);
        return false;
    }
    return fonts_->register_font_memory(family, std::move(bytes));
}

void MvPixiBridge::maybe_prewarm_heroine_tachi(std::string_view url) {
    if (!vfs_ || !decode_worker_.is_running() || url.size() < 20u) return;
    // Match `.../Tachi_<Name>/...` (case-insensitive `tachi_`, preserving exact `<Name>`).
    constexpr std::string_view kNeedle = "/tachi_";
    std::size_t pos = std::string_view::npos;
    auto low = [](char c) noexcept {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    for (std::size_t i = 0u; i + kNeedle.size() < url.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0u; j < kNeedle.size(); ++j) {
            if (low(url[i + j]) != kNeedle[j]) {
                ok = false;
                break;
            }
        }
        if (ok) {
            pos = i + kNeedle.size();
            break;
        }
    }
    if (pos == std::string_view::npos) return;
    const std::size_t slash = url.find('/', pos);
    if (slash == std::string_view::npos || slash <= pos || slash - pos > 32u) return;
    const std::string_view name = url.substr(pos, slash - pos);
    if (name == last_prewarmed_tachi_) return;
    if (full_ram_mode_) {
        for (const std::string& prev : full_ram_prewarmed_tachi_) {
            if (prev == name) {
                last_prewarmed_tachi_.assign(name);
                return;
            }
        }
        if (full_ram_prewarmed_tachi_.size() < 32u) {
            full_ram_prewarmed_tachi_.emplace_back(name);
        }
    }
    last_prewarmed_tachi_.assign(name);

    const int max_expr = full_ram_mode_ ? 11 : 8; // ~4.5 MiB Full-RAM / ~3.5 MiB Applet
    std::string cand;
    cand.reserve(80u);
    for (int expr = 1; expr <= max_expr; ++expr) {
        cand.clear();
        cand += "img/pictures/Tachi_";
        cand += name;
        cand += "/E_";
        cand += name;
        cand += "_StandingExpression";
        cand += std::to_string(expr);
        cand += "_0000.png";
        if (vfs_->exists(cand)) {
            decode_worker_.enqueue_prefetch(cand);
        }
    }
}

SurfaceId MvPixiBridge::create_surface(int width, int height) {
    const SurfaceId id = next_surface_id_++;
    surfaces_.emplace(id, std::make_unique<MvCanvas2D>(id, std::max(1, width), std::max(1, height),
                                                       fonts_.get(), &frame_epoch_));
    return id;
}

void MvPixiBridge::destroy_surface(SurfaceId id) noexcept {
    if (id == 0u) return;
    if (surfaces_.erase(id) > 0u) {
        try {
            destroyed_surfaces_.push_back(id);
        } catch (...) {
        }
    }
}

void MvPixiBridge::take_destroyed_surfaces(std::vector<SurfaceId>& out) {
    out.clear();
    if (!destroyed_surfaces_.empty()) {
        out.assign(destroyed_surfaces_.begin(), destroyed_surfaces_.end());
        destroyed_surfaces_.clear();
    }
}

MvCanvas2D* MvPixiBridge::find_surface(SurfaceId id) const noexcept {
    if (id == 0u) return nullptr;
    const auto it = surfaces_.find(id);
    return (it == surfaces_.end()) ? nullptr : it->second.get();
}

SurfaceId MvPixiBridge::surface_id_from_js(JSValueConst val) const noexcept {
    if (!ctx_ || !JS_IsObject(val)) return 0u;
    if (auto* box = static_cast<SurfaceBox*>(JS_GetOpaque(val, surface_class_id_))) {
        return box->id;
    }
    JSValue surf = (atoms_._surf != JS_ATOM_NULL)
                       ? JS_GetProperty(ctx_, val, atoms_._surf)
                       : JS_GetPropertyStr(ctx_, val, "_surf");
    SurfaceId id = 0u;
    if (JS_IsObject(surf)) {
        if (auto* box = static_cast<SurfaceBox*>(JS_GetOpaque(surf, surface_class_id_))) {
            id = box->id;
        }
    }
    JS_FreeValue(ctx_, surf);
    return id;
}

JSValue MvPixiBridge::wrap_surface_object(SurfaceId id) {
    JSValue obj = JS_NewObjectClass(ctx_, surface_class_id_);
    if (JS_IsException(obj)) {
        destroy_surface(id);
        return obj;
    }
    auto* box = new SurfaceBox{this, id};
    JS_SetOpaque(obj, box);
    return obj;
}

JSValue MvPixiBridge::wrap_audio_handle(AudioHandle h) {
    if (h == 0u || !ctx_) return JS_NULL;
    JSValue obj = JS_NewObjectClass(ctx_, audio_class_id_);
    if (JS_IsException(obj)) {
        if (audio_) audio_->destroy_voice(h);
        return obj;
    }
    auto* box = new AudioBox{this, h};
    JS_SetOpaque(obj, box);
    return obj;
}

AudioHandle MvPixiBridge::audio_handle_from_js(JSValueConst val) const noexcept {
    if (!ctx_ || !JS_IsObject(val)) return 0u;
    auto* box = static_cast<AudioBox*>(JS_GetOpaque(val, audio_class_id_));
    return box ? box->handle : 0u;
}

void MvPixiBridge::set_last_rendered_stage(JSValueConst stage) {
    if (!ctx_) return;
    if (!JS_IsUndefined(last_stage_)) JS_FreeValue(ctx_, last_stage_);
    last_stage_ = JS_IsObject(stage) ? JS_DupValue(ctx_, stage) : JS_UNDEFINED;
    rendered_stage_this_frame_ = JS_IsObject(stage);
}

bool MvPixiBridge::is_scene_transitioning() const noexcept {
    if (!ctx_ || atoms_.SceneManager == JS_ATOM_NULL) return false;
    JSValue global = JS_GetGlobalObject(ctx_);
    JSValue sm = JS_GetProperty(ctx_, global, atoms_.SceneManager);
    bool transitioning = false;
    if (JS_IsObject(sm)) {
        JSValue next_sc = JS_GetProperty(ctx_, sm, atoms_._nextScene);
        JSValue started = JS_GetProperty(ctx_, sm, atoms_._sceneStarted);
        const bool has_next = !JS_IsUndefined(next_sc) && !JS_IsNull(next_sc);
        const bool is_started = (JS_ToBool(ctx_, started) > 0);
        transitioning = has_next || !is_started;
        JS_FreeValue(ctx_, started);
        JS_FreeValue(ctx_, next_sc);
    }
    JS_FreeValue(ctx_, sm);
    JS_FreeValue(ctx_, global);
    return transitioning;
}

void MvPixiBridge::register_audio_listener(AudioHandle h, JSValueConst web_audio_obj) {
    if (!ctx_ || h == 0u || !JS_IsObject(web_audio_obj)) return;
    unregister_audio_listener(h);
    audio_objs_.emplace(h, JS_DupValue(ctx_, web_audio_obj));
}

void MvPixiBridge::unregister_audio_listener(AudioHandle h) {
    if (!ctx_ || h == 0u) return;
    auto it = audio_objs_.find(h);
    if (it != audio_objs_.end()) {
        // Erase BEFORE JS_FreeValue so re-entrant audio_finalizer cannot double-free!
        JSValue val = it->second;
        audio_objs_.erase(it);
        if (!JS_IsUndefined(val)) JS_FreeValue(ctx_, val);
    }
}

void MvPixiBridge::record_js_exception(std::string_view context_label) {
    if (!ctx_) return;
    JSValue exc = JS_GetException(ctx_);
    std::string msg = js_to_std_string(ctx_, exc);
    if (JS_IsObject(exc)) {
        JSValue stack = JS_GetPropertyStr(ctx_, exc, "stack");
        if (JS_IsString(stack)) {
            msg += "\n";
            msg += js_to_std_string(ctx_, stack);
        }
        JS_FreeValue(ctx_, stack);
    }
    JS_FreeValue(ctx_, exc);
    ++js_error_count_;
    last_error_ = std::string(context_label) + ": " + msg;
    winter::log_error("MvPixiBridge", "%s", last_error_.c_str());
#ifdef WINTER_SD_LOG
    // The core logger bounds individual records. Preserve separate QuickJS frames.
    if (sdlog::active()) {
        std::string_view trace(msg);
        for (int i = 0; i < 64; ++i) {
            const auto nl = trace.find('\n');
            if (nl == std::string_view::npos) break;
            trace.remove_prefix(nl + 1);
            const auto frame = trace.substr(0, trace.find('\n'));
            if (!frame.empty()) winter::log_error("JSStack", "%s", std::string(frame).c_str());
        }
    }
#endif
}

void MvPixiBridge::drain_jobs() {
    if (!rt_) return;
    JSContext* job_ctx = nullptr;
    for (int guard = 0; guard < 10000; ++guard) {
        const int rc = JS_ExecutePendingJob(rt_, &job_ctx);
        if (rc == 0) break;
        if (rc < 0) {
            record_js_exception("microtask");
        }
    }
}

bool MvPixiBridge::eval_code(std::string_view code, std::string_view filename, std::string& err) {
    if (!ctx_) {
        err = "MvPixiBridge: not initialized";
        return false;
    }
    JsStackTopGuard stack_guard(rt_, js_entry_depth_);
    const std::string fname(filename);
    std::string owned(code);
    JSValue res = JS_Eval(ctx_, owned.c_str(), owned.size(), fname.c_str(), JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(res)) {
        JS_FreeValue(ctx_, res);
        record_js_exception(filename);
        err = last_error_;
        return false;
    }
    JS_FreeValue(ctx_, res);
    drain_jobs();
    return true;
}

bool MvPixiBridge::eval_vfs_script(std::string_view virtual_path, std::string& err) {
    if (!vfs_) {
        err = "MvPixiBridge: null VFS";
        return false;
    }
    std::string text;
    if (!vfs_->read_text(virtual_path, text, err)) return false;
    if (text.size() >= 3u && static_cast<unsigned char>(text[0]) == 0xEFu &&
        static_cast<unsigned char>(text[1]) == 0xBBu &&
        static_cast<unsigned char>(text[2]) == 0xBFu) {
        text.erase(0u, 3u);
    }
    loaded_scripts_.emplace_back(virtual_path);
    return eval_code(text, virtual_path, err);
}

bool MvPixiBridge::patch_plugin_parameters(std::string& err) {
    return eval_code(kPluginLocalizationPatchJs, "<winter:plugin_l10n>", err);
}

bool MvPixiBridge::install_mv_post_hooks(std::string& err) {
    return eval_code(kMvPostHooksJs, "<winter:mv_post_hooks>", err);
}

bool MvPixiBridge::eval_to_string(std::string_view expr, std::string& out, std::string& err) {
    out.clear();
    if (!ctx_) {
        err = "MvPixiBridge: not initialized";
        return false;
    }
    JsStackTopGuard stack_guard(rt_, js_entry_depth_);
    std::string owned(expr);
    JSValue res = JS_Eval(ctx_, owned.c_str(), owned.size(), "<eval>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(res)) {
        JS_FreeValue(ctx_, res);
        record_js_exception("eval_to_string");
        err = last_error_;
        return false;
    }
    out = js_to_std_string(ctx_, res);
    JS_FreeValue(ctx_, res);
    return true;
}

void MvPixiBridge::set_text_transform(MvTextTransformFn fn) {
    text_transform_ = std::move(fn);
}

void MvPixiBridge::call_stage_update_transform(JSValueConst stage) {
    if (!ctx_ || !JS_IsObject(stage) || atoms_.updateTransform == JS_ATOM_NULL) return;
    JsStackTopGuard stack_guard(rt_, js_entry_depth_);
    JSValue fn = JS_GetProperty(ctx_, stage, atoms_.updateTransform);
    if (JS_IsFunction(ctx_, fn)) {
        JSValue res = JS_Call(ctx_, fn, stage, 0, nullptr);
        if (JS_IsException(res)) {
            record_js_exception("SceneExtractor.updateTransform");
        }
        JS_FreeValue(ctx_, res);
    }
    JS_FreeValue(ctx_, fn);
}

void MvPixiBridge::dispatch_input(const MvInputEvent& ev) {
    if (!ctx_) return;
    JsStackTopGuard stack_guard(rt_, js_entry_depth_);
    JSValue global = JS_GetGlobalObject(ctx_);
    JSValue fn = JS_GetPropertyStr(ctx_, global, "__winterDispatchInput");
    if (JS_IsFunction(ctx_, fn)) {
        JSValue args[7] = {
            JS_NewInt32(ctx_, static_cast<int32_t>(ev.kind)),
            JS_NewInt32(ctx_, static_cast<int32_t>(ev.key_code)),
            JS_NewInt32(ctx_, static_cast<int32_t>(ev.button)),
            JS_NewFloat64(ctx_, static_cast<double>(ev.x)),
            JS_NewFloat64(ctx_, static_cast<double>(ev.y)),
            JS_NewFloat64(ctx_, static_cast<double>(ev.delta_x)),
            JS_NewFloat64(ctx_, static_cast<double>(ev.delta_y)),
        };
        JSValue r = JS_Call(ctx_, fn, global, 7, args);
        if (JS_IsException(r)) record_js_exception("dispatch_input");
        JS_FreeValue(ctx_, r);
        for (auto& a : args) JS_FreeValue(ctx_, a);
    }
    JS_FreeValue(ctx_, fn);
    JS_FreeValue(ctx_, global);
    drain_jobs();
}

void MvPixiBridge::notify_audio_finished(const std::vector<AudioHandle>& finished) {
    if (!ctx_ || finished.empty()) return;
    for (AudioHandle h : finished) {
        auto it = audio_objs_.find(h);
        if (it == audio_objs_.end()) continue;
        JSValue obj = it->second;
        audio_objs_.erase(it);
        JSValue fn = JS_GetPropertyStr(ctx_, obj, "_onNativeStopped");
        if (JS_IsFunction(ctx_, fn)) {
            JSValue r = JS_Call(ctx_, fn, obj, 0, nullptr);
            if (JS_IsException(r)) record_js_exception("audio._onNativeStopped");
            JS_FreeValue(ctx_, r);
        }
        JS_FreeValue(ctx_, fn);
        JS_FreeValue(ctx_, obj);
    }
}

std::uint32_t MvPixiBridge::drain_async_decodes() {
    if (!ctx_) return 0u;
    std::vector<vfs::MvImageDecodeWorker::CompletedDecode> done;
    decode_worker_.drain_completed(done);
    if (done.empty()) return 0u;

    std::uint32_t processed = 0u;
    for (auto& item : done) {
        auto it = pending_async_decodes_.find(item.request_id);
        if (it == pending_async_decodes_.end()) continue;
        PendingAsyncDecode pending = std::move(it->second);
        pending_async_decodes_.erase(it);
        ++processed;

        int w = 1;
        int h = 1;
        if (MvCanvas2D* canvas = find_surface(pending.surface_id)) {
            if (item.ok && item.image && !item.image->empty()) {
                w = item.image->width;
                h = item.image->height;
                canvas->assign_image_shared(std::move(item.image));
            } else {
                if (is_known_original_missing(pending.url)) {
                    ++known_missing_asset_count_;
                } else {
                    ++missing_asset_count_;
                    winter::log_warn("MvPixiBridge", "Async missing/unreadable image fallback: %s (%s)",
                                     pending.url.c_str(), item.error.c_str());
                }
                vfs::RgbaImage fallback{};
                fallback.width = 1;
                fallback.height = 1;
                fallback.rgba.assign(4u, 0u);
                canvas->assign_image(std::move(fallback));
            }
        }

        if (JS_IsFunction(ctx_, pending.on_done)) {
            JSValue args[3] = {
                JS_TRUE,
                JS_NewInt32(ctx_, w),
                JS_NewInt32(ctx_, h),
            };
            JSValue r = JS_Call(ctx_, pending.on_done, JS_UNDEFINED, 3, args);
            if (JS_IsException(r)) record_js_exception("asyncDecode.onDone");
            JS_FreeValue(ctx_, r);
            for (auto& a : args) JS_FreeValue(ctx_, a);
        }
        if (!JS_IsUndefined(pending.on_done)) {
            JS_FreeValue(ctx_, pending.on_done);
        }
    }
    drain_jobs();
    return processed;
}

void MvPixiBridge::update_fast_scene_map_state() noexcept {
    if (!ctx_ || atoms_.SceneManager == JS_ATOM_NULL) {
        fast_current_map_id_ = 0;
        fast_current_scene_name_[0] = '\0';
        return;
    }
    JSValue global = JS_GetGlobalObject(ctx_);
    JSValue gmap = JS_GetProperty(ctx_, global, atoms_.gameMap);
    if (JS_IsObject(gmap)) {
        JSValue mid = JS_GetProperty(ctx_, gmap, atoms_._mapId);
        fast_current_map_id_ = js_to_i32(ctx_, mid, 0);
        JS_FreeValue(ctx_, mid);
    } else {
        fast_current_map_id_ = 0;
    }
    JS_FreeValue(ctx_, gmap);

    JSValue sm = JS_GetProperty(ctx_, global, atoms_.SceneManager);
    JSValue scene = JS_IsObject(sm) ? JS_GetProperty(ctx_, sm, atoms_._scene) : JS_UNDEFINED;
    if (JS_IsObject(scene)) {
        JSValue ctor = JS_GetProperty(ctx_, scene, atoms_.constructor);
        JSValue cname = JS_IsObject(ctor) ? JS_GetProperty(ctx_, ctor, atoms_.name) : JS_UNDEFINED;
        if (JS_IsString(cname)) {
            std::size_t len = 0u;
            const char* s = JS_ToCStringLen(ctx_, &len, cname);
            if (s) {
                const std::size_t n = std::min<std::size_t>(len, sizeof(fast_current_scene_name_) - 1u);
                std::memcpy(fast_current_scene_name_, s, n);
                fast_current_scene_name_[n] = '\0';
                JS_FreeCString(ctx_, s);
            } else {
                fast_current_scene_name_[0] = '\0';
            }
        } else {
            fast_current_scene_name_[0] = '\0';
        }
        JS_FreeValue(ctx_, cname);
        JS_FreeValue(ctx_, ctor);
    } else {
        fast_current_scene_name_[0] = '\0';
    }
    JS_FreeValue(ctx_, scene);
    JS_FreeValue(ctx_, sm);
    JS_FreeValue(ctx_, global);
}

void MvPixiBridge::step_frame(double dt_sec) {
    if (!ctx_) return;
    JsStackTopGuard stack_guard(rt_, js_entry_depth_);
    if (dt_sec <= 0.0 || !std::isfinite(dt_sec)) dt_sec = 1.0 / 60.0;
    now_ms_ += dt_sec * 1000.0;
    ++frame_epoch_;
    rendered_stage_this_frame_ = false;

    last_step_perf_ = MvStepPerfStats{};

    // 0. Non-blocking drain of Core 1 async image decodes BEFORE RAF/timers run.
    const std::uint64_t t_drain0 = now_monotonic_us();
    last_step_perf_.async_drain_count = drain_async_decodes();
    const std::uint64_t t_drain1 = now_monotonic_us();
    last_step_perf_.async_drain_us = (t_drain1 >= t_drain0) ? (t_drain1 - t_drain0) : 0u;

    const std::uint64_t t_raf0 = t_drain1;
    // 1. Fire due setTimeout / setInterval callbacks (snapshot to handle re-entrant edits).
    std::vector<JSValue> due;
    for (auto& t : timers_) {
        if (t.cancelled || t.fire_ms > now_ms_) continue;
        due.push_back(JS_DupValue(ctx_, t.fn));
        if (t.interval_ms > 0.0) {
            t.fire_ms += t.interval_ms;
            if (t.fire_ms <= now_ms_) t.fire_ms = now_ms_ + t.interval_ms;
        } else {
            t.cancelled = true;
        }
    }
    for (JSValue fn : due) {
        JSValue r = JS_Call(ctx_, fn, JS_UNDEFINED, 0, nullptr);
        if (JS_IsException(r)) record_js_exception("timer");
        JS_FreeValue(ctx_, r);
        JS_FreeValue(ctx_, fn);
    }
    timers_.erase(
        std::remove_if(timers_.begin(), timers_.end(),
                       [&](TimerEntry& t) {
                           if (!t.cancelled) return false;
                           if (!JS_IsUndefined(t.fn)) JS_FreeValue(ctx_, t.fn);
                           return true;
                       }),
        timers_.end());
    drain_jobs();

    // 2. Pump requestAnimationFrame callbacks queued before this tick (drives SceneManager.update).
    std::vector<RafEntry> batch;
    batch.swap(rafs_);
    for (auto& r : batch) {
        if (!r.cancelled && JS_IsFunction(ctx_, r.fn)) {
            JSValue ts = JS_NewFloat64(ctx_, now_ms_);
            JSValue res = JS_Call(ctx_, r.fn, JS_UNDEFINED, 1, &ts);
            if (JS_IsException(res)) record_js_exception("requestAnimationFrame");
            JS_FreeValue(ctx_, res);
            JS_FreeValue(ctx_, ts);
        }
        if (!JS_IsUndefined(r.fn)) JS_FreeValue(ctx_, r.fn);
    }
    drain_jobs();

    // 3. Advance audio sink and deliver any natural EOF stop callbacks (e.g. ME finish -> BGM resume).
    if (audio_) {
        std::vector<AudioHandle> finished;
        audio_->tick(dt_sec, finished);
        notify_audio_finished(finished);
        drain_jobs();
    }

    const std::uint64_t t_raf1 = now_monotonic_us();
    last_step_perf_.timers_raf_us = (t_raf1 >= t_raf0) ? (t_raf1 - t_raf0) : 0u;
    last_step_perf_.core1_pending = decode_worker_.pending_count();
    last_step_perf_.core1_cache_bytes = decode_worker_.cache_bytes();
    last_step_perf_.core1_dedup_hits = decode_worker_.dedup_hit_count();
    update_fast_scene_map_state();
}

void MvPixiBridge::query_ui_input_state(MvUiInputState& out_state) {
    out_state = MvUiInputState{};
    if (!ctx_ || atoms_.SceneManager == JS_ATOM_NULL) return;
    JsStackTopGuard stack_guard(rt_, js_entry_depth_);

    auto get_int_atom = [&](JSValueConst obj, JSAtom atom, int def = 0) noexcept -> int {
        if (!JS_IsObject(obj)) return def;
        JSValue v = JS_GetProperty(ctx_, obj, atom);
        int32_t out = def;
        if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
            int32_t tmp = def;
            if (JS_ToInt32(ctx_, &tmp, v) == 0) out = tmp;
        }
        JS_FreeValue(ctx_, v);
        return static_cast<int>(out);
    };
    auto get_num_atom = [&](JSValueConst obj, JSAtom atom, double def = 0.0) noexcept -> double {
        if (!JS_IsObject(obj)) return def;
        JSValue v = JS_GetProperty(ctx_, obj, atom);
        double out = def;
        if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
            double tmp = def;
            if (JS_ToFloat64(ctx_, &tmp, v) == 0 && std::isfinite(tmp)) out = tmp;
        }
        JS_FreeValue(ctx_, v);
        return out;
    };
    auto get_bool_atom = [&](JSValueConst obj, JSAtom atom, bool def = false) noexcept -> bool {
        if (!JS_IsObject(obj)) return def;
        JSValue v = JS_GetProperty(ctx_, obj, atom);
        bool out = def;
        if (!JS_IsUndefined(v)) out = (JS_ToBool(ctx_, v) > 0);
        JS_FreeValue(ctx_, v);
        return out;
    };

    JSValue global = JS_GetGlobalObject(ctx_);

    // 1. Active switches -> Winter Memories MousePointerExtend cursor icon
    //    (S78->4, S10->2, S11->3, S25->4, S8->5, else 1) & PictureCallCommon InvalidSwitch (Switch 7).
    JSValue switches_obj = JS_GetProperty(ctx_, global, atoms_.gameSwitches);
    JSValue sw_data = JS_IsObject(switches_obj)
                          ? JS_GetProperty(ctx_, switches_obj, atoms_._data)
                          : JS_UNDEFINED;
    auto read_switch = [&](int id) noexcept -> bool {
        if (id <= 0 || !JS_IsArray(sw_data)) return false;
        JSValue v = JS_GetPropertyUint32(ctx_, sw_data, static_cast<std::uint32_t>(id));
        const bool b = (JS_ToBool(ctx_, v) > 0);
        JS_FreeValue(ctx_, v);
        return b;
    };
    if (read_switch(78)) out_state.active_cursor_icon = 4;
    else if (read_switch(10)) out_state.active_cursor_icon = 2;
    else if (read_switch(11)) out_state.active_cursor_icon = 3;
    else if (read_switch(25)) out_state.active_cursor_icon = 4;
    else if (read_switch(8)) out_state.active_cursor_icon = 5;
    else out_state.active_cursor_icon = 1;

    JSValue vars_obj = JS_GetProperty(ctx_, global, atoms_.gameVariables);
    JSValue var_data = JS_IsObject(vars_obj)
                           ? JS_GetProperty(ctx_, vars_obj, atoms_._data)
                           : JS_UNDEFINED;
    auto read_var = [&](int id) noexcept -> int {
        if (id <= 0 || !JS_IsArray(var_data)) return 0;
        JSValue v = JS_GetPropertyUint32(ctx_, var_data, static_cast<std::uint32_t>(id));
        int32_t out = 0;
        if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
            int32_t tmp = 0;
            if (JS_ToInt32(ctx_, &tmp, v) == 0) out = tmp;
        }
        JS_FreeValue(ctx_, v);
        return static_cast<int>(out);
    };

    const bool pcc_disabled =
        (pcc_invalid_switch_id_ > 0) && read_switch(pcc_invalid_switch_id_);
    out_state.is_picture_input_disabled = pcc_disabled;

    // Read-only gameplay telemetry directly from $gameSwitches / $gameVariables (zero mutation).
    out_state.hub_location_id = read_var(41);
    out_state.right_panel_page = read_var(20);
    out_state.skill_holder_tab = read_var(44);
    out_state.gauge_bar_y = read_var(180);
    if (out_state.gauge_bar_y <= 0) out_state.gauge_bar_y = 350;
    out_state.gauge_level = read_var(178);
    out_state.is_gauge_locked = read_switch(5);
    out_state.is_skill_following = read_switch(25);
    out_state.is_position_swap = read_switch(78);
    out_state.is_diary_secret = read_switch(277);

    auto call_bool_method = [&](JSValueConst obj, JSAtom method_atom) -> bool {
        if (!JS_IsObject(obj)) return false;
        JSValue fn = JS_GetProperty(ctx_, obj, method_atom);
        bool res = false;
        if (JS_IsFunction(ctx_, fn)) {
            JSValue r = JS_Call(ctx_, fn, obj, 0, nullptr);
            if (!JS_IsException(r)) {
                res = (JS_ToBool(ctx_, r) > 0);
            } else {
                JS_FreeValue(ctx_, JS_GetException(ctx_));
            }
            JS_FreeValue(ctx_, r);
        }
        JS_FreeValue(ctx_, fn);
        return res;
    };

    // 2. Scene class & active $gameMap status
    JSValue sm = JS_GetProperty(ctx_, global, atoms_.SceneManager);
    JSValue scene = JS_IsObject(sm) ? JS_GetProperty(ctx_, sm, atoms_._scene) : JS_UNDEFINED;
    JSValue next_scene = JS_IsObject(sm) ? JS_GetProperty(ctx_, sm, atoms_._nextScene) : JS_UNDEFINED;
    const bool has_next_scene = JS_IsObject(next_scene);
    JS_FreeValue(ctx_, next_scene);
    out_state.is_scene_changing = has_next_scene;
    JSValue gmap = JS_GetProperty(ctx_, global, atoms_.gameMap);

    int map_id = 0;
    if (JS_IsObject(scene)) {
        JSValue ctor = JS_GetProperty(ctx_, scene, atoms_.constructor);
        JSValue cname = JS_IsObject(ctor) ? JS_GetProperty(ctx_, ctor, atoms_.name) : JS_UNDEFINED;
        const std::string scene_name = js_to_std_string(ctx_, cname);
        JS_FreeValue(ctx_, cname);
        JS_FreeValue(ctx_, ctor);

        {
            const std::size_t n =
                std::min<std::size_t>(scene_name.size(), sizeof(fast_current_scene_name_) - 1u);
            std::memcpy(fast_current_scene_name_, scene_name.data(), n);
            fast_current_scene_name_[n] = '\0';
        }

        out_state.is_map_scene = (scene_name == "Scene_Map");
        if (scene_name.empty() || scene_name == "Scene_Boot" || has_next_scene) {
            out_state.is_loading_transition = true;
        }
        if (out_state.is_map_scene && !out_state.is_loading_transition) {
            JSValue dmap = JS_GetProperty(ctx_, global, atoms_.dataMap);
            const bool map_missing = JS_IsNull(dmap) || JS_IsUndefined(dmap);
            JS_FreeValue(ctx_, dmap);
            if (map_missing) {
                out_state.is_loading_transition = true;
            } else {
                JSValue gplayer = JS_GetProperty(ctx_, global, atoms_.gamePlayer);
                if (JS_IsObject(gplayer) && get_bool_atom(gplayer, atoms_._transferring, false)) {
                    out_state.is_loading_transition = true;
                }
                JS_FreeValue(ctx_, gplayer);
            }
        }
        if (get_int_atom(scene, atoms_._fadeDuration, 0) > 0) {
            out_state.is_screen_fading = true;
        }
        if (!out_state.is_map_scene) {
            out_state.is_choice_or_menu = true;
            out_state.map_id = 0;
            event_had_modal_ = false;
            event_modal_map_id_ = -1;
        } else {
            map_id = JS_IsObject(gmap) ? get_int_atom(gmap, atoms_._mapId, 0) : 0;
            fast_current_map_id_ = map_id;
            out_state.map_id = map_id;
            out_state.can_tasukete = (map_id == 10) && read_switch(174) && !read_switch(41);
            out_state.hub_shortcuts_active = read_switch(1);
            out_state.can_switch_skill_tab =
                read_switch(1) && !read_switch(240) && !read_switch(78) && !read_switch(1635) &&
                !read_switch(6) && !read_switch(255) && !read_switch(60) && !read_switch(42) &&
                !read_switch(39) && !read_switch(25) && !read_switch(359) && !read_switch(86) &&
                !read_switch(3) && !read_switch(1700);
            const bool ce120_cum_ok =
                read_switch(1) && !read_switch(240) && !read_switch(78) && !read_switch(1635) &&
                !read_switch(6) && !read_switch(255) && !read_switch(60) && !read_switch(42) &&
                !read_switch(39) && !read_switch(25) && read_switch(41) && read_switch(356) &&
                !read_switch(115);
            const bool map26_cum_ok =
                (map_id == 26) && read_switch(355) && !read_switch(115) &&
                !read_switch(78) && !read_switch(25);
            out_state.can_manual_cum = ce120_cum_ok || map26_cum_ok;
            out_state.can_menko_challenge =
                (map_id == 10) && out_state.hub_shortcuts_active && read_switch(622) &&
                !read_switch(177) && !read_switch(25) && !read_switch(39) && !read_switch(23) &&
                (read_var(41) != 99) && !read_switch(1659);
            if (out_state.can_switch_skill_tab && !read_switch(115) && JS_IsObject(gmap)) {
                JSValue ces = JS_GetProperty(ctx_, gmap, atoms_._commonEvents);
                if (JS_IsArray(ces)) {
                    const int nce = get_int_atom(ces, atoms_.length, 0);
                    for (int ci = 0; ci < nce; ++ci) {
                        JSValue ce =
                            JS_GetPropertyUint32(ctx_, ces, static_cast<std::uint32_t>(ci));
                        if (JS_IsObject(ce) && get_int_atom(ce, atoms_._commonEventId, 0) == 120) {
                            JSValue ce_interp = JS_GetProperty(ctx_, ce, atoms_._interpreter);
                            if (JS_IsObject(ce_interp)) {
                                JSValue ce_list = JS_GetProperty(ctx_, ce_interp, atoms_._list);
                                out_state.is_skill_tab_switching =
                                    !JS_IsNull(ce_list) && !JS_IsUndefined(ce_list);
                                JS_FreeValue(ctx_, ce_list);
                            }
                            JS_FreeValue(ctx_, ce_interp);
                            JS_FreeValue(ctx_, ce);
                            break;
                        }
                        JS_FreeValue(ctx_, ce);
                    }
                }
                JS_FreeValue(ctx_, ces);
            }
            out_state.is_call_heroine_placement = (map_id == 10) && read_switch(1636);
            out_state.active_couple_target_id = 0;
            out_state.is_parallel_selector_active =
                (map_id == 10) &&
                (read_switch(1158) || read_switch(1636) || read_switch(1694) || read_switch(1817));

            // Check TMMapHpGauge gaugeT (index 19 = 'T', "心情值" at x=200..550, y=0..42)
            {
                JSValue hp_win = JS_GetProperty(ctx_, scene, atoms_._mapHpGaugeWindow);
                if (JS_IsObject(hp_win) && get_bool_atom(hp_win, atoms_.visible, false)) {
                    const double hp_op = get_num_atom(hp_win, atoms_.openness, 0.0);
                    const bool hp_opening = get_bool_atom(hp_win, atoms_._opening, false);
                    JSValue gsys = JS_GetProperty(ctx_, global, atoms_.gameSystem);
                    const bool sys_vis =
                        JS_IsObject(gsys) && get_bool_atom(gsys, atoms_._visibleMapHpGauge, false);
                    if (hp_op > 0.0 || hp_opening || sys_vis) {
                        bool gauge_t_on = false;
                        bool checked_sys = false;
                        if (JS_IsObject(gsys)) {
                            JSValue sgv = JS_GetProperty(ctx_, gsys, atoms_._visibleMapHpGauges);
                            if (JS_IsArray(sgv)) {
                                checked_sys = true;
                                JSValue gt = JS_GetPropertyUint32(ctx_, sgv, 19u);
                                gauge_t_on = (JS_ToBool(ctx_, gt) > 0);
                                JS_FreeValue(ctx_, gt);
                            }
                            JS_FreeValue(ctx_, sgv);
                        }
                        if (!checked_sys) {
                            JSValue gv = JS_GetProperty(ctx_, hp_win, atoms_._gaugeVisible);
                            if (JS_IsArray(gv)) {
                                JSValue gt2 = JS_GetPropertyUint32(ctx_, gv, 19u);
                                gauge_t_on = (JS_ToBool(ctx_, gt2) > 0);
                                JS_FreeValue(ctx_, gt2);
                            }
                            JS_FreeValue(ctx_, gv);
                        }
                        out_state.has_top_hp_gauge = gauge_t_on;
                    }
                    JS_FreeValue(ctx_, gsys);
                }
                JS_FreeValue(ctx_, hp_win);
            }

            // Classify all 23 MvGameplayMode states strictly from read-only map_id + switches/vars.
            if (map_id == 7 && read_switch(241)) {
                out_state.gameplay_mode = MvGameplayMode::Calligraphy;
            } else if (map_id == 34 && read_switch(386)) {
                out_state.gameplay_mode = MvGameplayMode::MathDrill;
            } else if (map_id == 36 && read_switch(386)) {
                out_state.gameplay_mode = MvGameplayMode::Dishwash;
            } else if (map_id == 101 && read_switch(390)) {
                out_state.gameplay_mode = MvGameplayMode::PullUp;
            } else if (map_id == 114 && read_switch(1208)) {
                out_state.gameplay_mode = MvGameplayMode::CampfireCook;
            } else if (map_id == 114 && read_switch(1217) && !read_switch(1204)) {
                out_state.gameplay_mode = MvGameplayMode::CampfireSelect;
            } else if (map_id == 150 && read_switch(1060)) {
                out_state.gameplay_mode = MvGameplayMode::MenkoMaint;
            } else if (map_id == 155 && read_switch(1221) && !read_switch(1222)) {
                out_state.gameplay_mode = MvGameplayMode::WaiterServe;
            } else if (map_id == 156 && read_switch(1181) && !read_switch(1182)) {
                out_state.gameplay_mode = MvGameplayMode::RingToss;
            } else if (map_id == 157 && read_switch(1163) && !read_switch(1161)) {
                out_state.gameplay_mode = MvGameplayMode::ShootingGallery;
            } else if ((map_id == 18 || map_id == 19 || map_id == 20) && read_switch(301)) {
                out_state.gameplay_mode = MvGameplayMode::SleepDrag;
            } else if ((map_id == 4 && read_switch(279)) || (map_id == 146 && read_switch(966))) {
                out_state.gameplay_mode = MvGameplayMode::DiaryScreen;
            } else if ((map_id == 9 && read_switch(613)) || (map_id == 53 && read_switch(1116))) {
                out_state.gameplay_mode = MvGameplayMode::CharacterSelect;
            } else if (map_id == 148 && read_switch(969)) {
                out_state.gameplay_mode = MvGameplayMode::RightClickAdvance;
            } else if (read_switch(602)) {
                out_state.gameplay_mode =
                    read_switch(603) ? MvGameplayMode::FishingHit : MvGameplayMode::FishingWait;
            } else if (read_switch(626) && !read_switch(632)) {
                out_state.gameplay_mode = MvGameplayMode::MenkoBattle;
            } else if (read_switch(1052) || read_switch(1056)) {
                out_state.gameplay_mode = MvGameplayMode::LaptopApp;
            } else if (read_switch(39)) {
                out_state.gameplay_mode = MvGameplayMode::CameraAim;
            } else if (read_switch(41) || read_switch(78)) {
                out_state.gameplay_mode = MvGameplayMode::HSceneGauge;
            } else if (read_switch(3) && out_state.right_panel_page == 1) {
                out_state.gameplay_mode = MvGameplayMode::RightPanelPage1;
            } else if (read_switch(3) && out_state.right_panel_page == 2) {
                out_state.gameplay_mode = MvGameplayMode::RightPanelPage2;
            } else {
                out_state.gameplay_mode = MvGameplayMode::NormalHub;
            }
            if (JS_IsObject(gmap)) {
                out_state.is_event_running = call_bool_method(gmap, atoms_.isEventRunning);
                if (out_state.is_event_running) {
                    bool from_hover =
                        get_bool_atom(global, atoms_.__winterMapInterpFromHover, false);
                    if (!from_hover) {
                        JSValue interp = JS_GetProperty(ctx_, gmap, atoms_._interpreter);
                        from_hover = JS_IsObject(interp) &&
                                     get_bool_atom(interp, atoms_._winterFromHover, false);
                        JS_FreeValue(ctx_, interp);
                    }
                    if (from_hover && !call_bool_method(gmap, atoms_.isAnyEventStarting)) {
                        out_state.is_event_running = false;
                        out_state.is_hover_event_running = true;
                    }
                }
                // Zero-alloc walk of $gameMap._interpreter -> _childInterpreter (max 8 hops)
                // using pre-interned atoms to populate active_event_id, active_common_event_id,
                // and interp_depth for USB telemetry without any JS_Eval.
                JSValue cur_interp = JS_GetProperty(ctx_, gmap, atoms_._interpreter);
                if (JS_IsObject(cur_interp)) {
                    JSValue root_list = JS_GetProperty(ctx_, cur_interp, atoms_._list);
                    const bool root_running =
                        !JS_IsNull(root_list) && !JS_IsUndefined(root_list);
                    JS_FreeValue(ctx_, root_list);
                    if (root_running) {
                        int ev_id = get_int_atom(cur_interp, atoms_._eventId, 0);
                        int ce_id = get_int_atom(cur_interp, atoms_._winterCeId, 0);
                        std::uint8_t depth = 1u;
                        for (int hop = 0; hop < 8; ++hop) {
                            JSValue child =
                                JS_GetProperty(ctx_, cur_interp, atoms_._childInterpreter);
                            if (!JS_IsObject(child)) {
                                JS_FreeValue(ctx_, child);
                                break;
                            }
                            JSValue child_list = JS_GetProperty(ctx_, child, atoms_._list);
                            const bool child_running =
                                !JS_IsNull(child_list) && !JS_IsUndefined(child_list);
                            JS_FreeValue(ctx_, child_list);
                            if (!child_running) {
                                JS_FreeValue(ctx_, child);
                                break;
                            }
                            const int child_ev = get_int_atom(child, atoms_._eventId, 0);
                            const int child_ce = get_int_atom(child, atoms_._winterCeId, 0);
                            if (child_ev > 0 && ev_id == 0) ev_id = child_ev;
                            if (child_ce > 0) ce_id = child_ce;
                            ++depth;
                            JS_FreeValue(ctx_, cur_interp);
                            cur_interp = child;
                        }
                        out_state.active_event_id = ev_id;
                        out_state.active_common_event_id = ce_id;
                        out_state.interp_depth = depth;
                    }
                }
                JS_FreeValue(ctx_, cur_interp);
            }
        }
    } else {
        out_state.is_loading_transition = true;
    }

    // 3. Message busy, blocking open/closing message windows, & choice queued
    //    (Zero JS_Call raw field checks on real Game_Message objects; fallback to method calls
    //     only for minimal synthetic mocks without `_texts`.)
    auto inspect_message_pair = [&](JSValueConst win, JSValueConst mobj) {
        const bool has_win = JS_IsObject(win);
        const bool has_msg = JS_IsObject(mobj);
        if (!has_win && !has_msg) return;

        const bool last_text =
            has_msg && get_bool_atom(mobj, atoms_._lastText, false);
        bool is_choice = false;
        bool is_num = false;
        bool is_item = false;
        bool msg_busy = false;

        if (has_msg) {
            JSValue texts_v = JS_GetProperty(ctx_, mobj, atoms_._texts);
            if (JS_IsArray(texts_v)) {
                const bool has_text = get_int_atom(texts_v, atoms_.length, 0) > 0;
                JSValue choices_v = JS_GetProperty(ctx_, mobj, atoms_._choices);
                const bool has_choices =
                    JS_IsArray(choices_v) && get_int_atom(choices_v, atoms_.length, 0) > 0;
                JS_FreeValue(ctx_, choices_v);
                const bool has_num = get_int_atom(mobj, atoms_._numInputVariableId, 0) > 0;
                const bool has_item = get_int_atom(mobj, atoms_._itemChoiceVariableId, 0) > 0;
                is_choice = !last_text && has_choices;
                is_num = !last_text && has_num;
                is_item = !last_text && has_item;
                const bool can_move = get_bool_atom(mobj, atoms_._canMovePlayer, false);
                msg_busy = !can_move && !last_text && (has_text || has_choices || has_num || has_item);
            } else {
                is_choice = !last_text && call_bool_method(mobj, atoms_.isChoice);
                is_num = !last_text && call_bool_method(mobj, atoms_.isNumberInput);
                is_item = !last_text && call_bool_method(mobj, atoms_.isItemChoice);
                JSValue emw_fn = JS_GetProperty(ctx_, mobj, atoms_.isEmwBusy);
                if (JS_IsFunction(ctx_, emw_fn)) {
                    JSValue r = JS_Call(ctx_, emw_fn, mobj, 0, nullptr);
                    if (!JS_IsException(r)) {
                        msg_busy = (JS_ToBool(ctx_, r) > 0);
                    } else {
                        JS_FreeValue(ctx_, JS_GetException(ctx_));
                    }
                    JS_FreeValue(ctx_, r);
                } else {
                    msg_busy = call_bool_method(mobj, atoms_.isBusy);
                }
                JS_FreeValue(ctx_, emw_fn);
            }
            JS_FreeValue(ctx_, texts_v);
        }

        const bool msg_has_input = is_choice || is_num || is_item;
        if (is_choice) out_state.is_choice_queued = true;

        bool win_open = false;
        bool ambient_flag = false;
        if (has_win) {
            const bool hidden_by_plugin =
                get_bool_atom(win, atoms_._hideByMessageWindowHidden, false);
            const bool vis = get_bool_atom(win, atoms_.visible, true) || hidden_by_plugin;
            const double op = get_num_atom(win, atoms_.openness, 0.0);
            win_open = vis && (op > 0.0);
            ambient_flag = get_bool_atom(win, atoms_._winterAmbientBubble, false);
        }

        const bool prohibit_close =
            has_msg && !get_bool_atom(mobj, atoms_._permissionClose, true);

        // Drop `!pcc_disabled` when `prohibit_close && !is_event_running && !msg_has_input` so
        // Map010 EV040 (Sw[1817]) & EV171 (Sw[1158]) EMW 終了禁止 hints never softlock input!
        // Also keep finished (`!msg_busy`) EMW 終了禁止 hints non-blocking during live H-Scene
        // speed-tier animation swaps (`EV013`: Sw[41] && !Sw[42] && !Sw[60] && !Sw[78] && !Sw[116])
        // so holding ZR never gets released inside CE0128's vanilla Var[180]==283..284 overlap
        // (which otherwise oscillates EV013 infinitely between tiers 1 and 2).
        const bool hscene_speed_swap =
            out_state.gameplay_mode == MvGameplayMode::HSceneGauge &&
            !out_state.is_position_swap &&
            read_switch(41) && !read_switch(42) && !read_switch(60) && !read_switch(116);
        const bool is_ambient =
            out_state.is_map_scene &&
            !msg_has_input &&
            ((!out_state.is_event_running && (prohibit_close || (ambient_flag && !msg_busy))) ||
             (hscene_speed_swap && (prohibit_close || ambient_flag) && !msg_busy));

        if (is_ambient) return;
        if (msg_busy) out_state.is_message_busy = true;
        if (win_open || msg_busy) out_state.has_blocking_message_window = true;
    };

    {
        JSValue gm_default = JS_GetProperty(ctx_, global, atoms_.gameMessage);
        bool inspected_scene_msgs = false;
        if (JS_IsObject(scene)) {
            JSValue ex_wins = JS_GetProperty(ctx_, scene, atoms_._messageExWindows);
            if (JS_IsArray(ex_wins)) {
                const int nw = get_int_atom(ex_wins, atoms_.length, 0);
                for (int i = 0; i < nw; ++i) {
                    JSValue w = JS_GetPropertyUint32(ctx_, ex_wins, static_cast<std::uint32_t>(i));
                    if (JS_IsObject(w)) {
                        inspected_scene_msgs = true;
                        JSValue m = JS_GetProperty(ctx_, w, atoms_._gameMessage);
                        if (JS_IsObject(m)) {
                            inspect_message_pair(w, m);
                        } else if (i == 0 && JS_IsObject(gm_default)) {
                            inspect_message_pair(w, gm_default);
                        } else {
                            inspect_message_pair(w, JS_UNDEFINED);
                        }
                        JS_FreeValue(ctx_, m);
                    }
                    JS_FreeValue(ctx_, w);
                }
            }
            JS_FreeValue(ctx_, ex_wins);

            if (!inspected_scene_msgs) {
                JSValue mw = JS_GetProperty(ctx_, scene, atoms_._messageWindow);
                if (JS_IsObject(mw)) {
                    inspected_scene_msgs = true;
                    JSValue m = JS_GetProperty(ctx_, mw, atoms_._gameMessage);
                    inspect_message_pair(mw, JS_IsObject(m) ? m : gm_default);
                    JS_FreeValue(ctx_, m);
                }
                JS_FreeValue(ctx_, mw);
            }
        }

        if (!inspected_scene_msgs) {
            inspect_message_pair(JS_UNDEFINED, gm_default);
            JSValue gmex = JS_GetProperty(ctx_, global, atoms_.gameMessageEx);
            if (JS_IsObject(gmex)) {
                JSValue wfn = JS_GetProperty(ctx_, gmex, atoms_.windows);
                if (JS_IsFunction(ctx_, wfn)) {
                    JSValue wins = JS_Call(ctx_, wfn, gmex, 0, nullptr);
                    if (JS_IsArray(wins)) {
                        const int nw = get_int_atom(wins, atoms_.length, 0);
                        for (int i = 0; i < nw; ++i) {
                            JSValue w = JS_GetPropertyUint32(ctx_, wins, static_cast<std::uint32_t>(i));
                            inspect_message_pair(JS_UNDEFINED, w);
                            JS_FreeValue(ctx_, w);
                        }
                    } else if (JS_IsException(wins)) {
                        JS_FreeValue(ctx_, JS_GetException(ctx_));
                    }
                    JS_FreeValue(ctx_, wins);
                }
                JS_FreeValue(ctx_, wfn);
            }
            JS_FreeValue(ctx_, gmex);
        }
        JS_FreeValue(ctx_, gm_default);
    }

    // 4. Scene_Map selectable/closing windows, dialogue session latch, interactive pictures,
    //    PictureDrag targets, and parallel map hover hotspots (Vars 39/40).
    if (JS_IsObject(scene) && out_state.is_map_scene) {
        bool any_active_sel = false;
        bool any_open_sel = false;
        auto classify_selectable_window = [&](JSValueConst win) {
            if (!JS_IsObject(win)) return;
            if (!get_bool_atom(win, atoms_.visible, true)) return;
            if (get_num_atom(win, atoms_.openness, 0.0) <= 0.0) return;
            JSValue mfn = JS_GetProperty(ctx_, win, atoms_.maxItems);
            bool selectable = false;
            if (JS_IsFunction(ctx_, mfn)) {
                JSValue r = JS_Call(ctx_, mfn, win, 0, nullptr);
                if (!JS_IsException(r)) {
                    selectable = (js_to_i32(ctx_, r, 0) > 0);
                } else {
                    JS_FreeValue(ctx_, JS_GetException(ctx_));
                }
                JS_FreeValue(ctx_, r);
            } else {
                JSValue idxv = JS_GetProperty(ctx_, win, atoms_._index);
                selectable = JS_IsNumber(idxv);
                JS_FreeValue(ctx_, idxv);
            }
            JS_FreeValue(ctx_, mfn);
            if (!selectable) return;
            any_open_sel = true;
            if (get_bool_atom(win, atoms_.active, false)) {
                any_active_sel = true;
            }
        };

        JSValue wl = JS_GetProperty(ctx_, scene, atoms_._windowLayer);
        if (JS_IsObject(wl)) {
            JSValue wch = JS_GetProperty(ctx_, wl, atoms_.children);
            if (JS_IsArray(wch)) {
                const int nw = get_int_atom(wch, atoms_.length, 0);
                for (int i = 0; i < nw && !any_active_sel; ++i) {
                    JSValue win = JS_GetPropertyUint32(ctx_, wch, static_cast<std::uint32_t>(i));
                    classify_selectable_window(win);
                    JS_FreeValue(ctx_, win);
                }
            }
            JS_FreeValue(ctx_, wch);
        }
        JS_FreeValue(ctx_, wl);

        if (!any_active_sel) {
            JSValue evs = JS_GetProperty(ctx_, scene, atoms_._eventSelectorWindow);
            classify_selectable_window(evs);
            JS_FreeValue(ctx_, evs);
        }

        out_state.is_choice_or_menu = any_active_sel;
        out_state.has_closing_modal_window = any_open_sel && !any_active_sel;

        if (map_id != event_modal_map_id_) {
            event_modal_map_id_ = map_id;
            event_had_modal_ = false;
        }
        const bool modal_now =
            out_state.is_message_busy || out_state.has_blocking_message_window ||
            out_state.is_choice_or_menu || out_state.has_closing_modal_window;
        if (out_state.is_event_running) {
            if (modal_now) event_had_modal_ = true;
        } else {
            event_had_modal_ = false;
        }
        out_state.has_active_dialogue_session = event_had_modal_;

        // Screen brightness, interactive pictures ($gameScreen._pictureCidArray) & PictureDrag (_pictureDidArray)
        JSValue gscr = JS_GetProperty(ctx_, global, atoms_.gameScreen);
        if (JS_IsObject(gscr)) {
            const double br = get_num_atom(gscr, atoms_._brightness, 255.0);
            const int br_clamped = std::clamp(static_cast<int>(std::lround(br)), 0, 255);
            out_state.screen_brightness = static_cast<std::uint8_t>(br_clamped);
            if (br < 245.0) {
                out_state.is_screen_fading = true;
            }
        }
        out_state.is_blackout_event_loading =
            out_state.is_map_scene &&
            (out_state.is_screen_fading || out_state.screen_brightness < 245u) &&
            out_state.is_event_running &&
            !out_state.is_message_busy &&
            !out_state.has_blocking_message_window &&
            !out_state.is_choice_or_menu;
        out_state.is_hub_transient_reload =
            (map_id == 10) && out_state.hub_shortcuts_active &&
            out_state.is_picture_input_disabled && !out_state.is_message_busy &&
            !out_state.has_blocking_message_window && !out_state.is_screen_fading &&
            !out_state.is_choice_or_menu &&
            (read_switch(74) || (!out_state.is_event_running && !read_switch(3)));
        JSValue cid_arr = JS_IsObject(gscr)
                              ? JS_GetProperty(ctx_, gscr, atoms_._pictureCidArray)
                              : JS_UNDEFINED;
        JSValue did_arr = JS_IsObject(gscr)
                              ? JS_GetProperty(ctx_, gscr, atoms_._pictureDidArray)
                              : JS_UNDEFINED;
        JSValue spr = JS_GetProperty(ctx_, scene, atoms_._spriteset);
        JSValue pcont = JS_IsObject(spr)
                            ? JS_GetProperty(ctx_, spr, atoms_._pictureContainer)
                            : JS_UNDEFINED;
        JSValue pch = JS_UNDEFINED;
        if (JS_IsObject(pcont)) {
            pch = JS_GetProperty(ctx_, pcont, atoms_._winterActiveCh);
            if (!JS_IsArray(pch)) {
                JS_FreeValue(ctx_, pch);
                pch = JS_GetProperty(ctx_, pcont, atoms_.children);
            }
        }

        // CE0118 read-only guard for Skill Holder Pic #10..14 (Var[276..280] != 0, Var[116..120] != 1)
        const bool skill_holder_active =
            read_switch(1) && !read_switch(240) && !read_switch(6) && !read_switch(255) &&
            !read_switch(451) && !read_switch(115) && !read_switch(1636) && !read_switch(23) &&
            !read_switch(78) && !read_switch(86) && !read_switch(3) && !read_switch(25);

        pic_hit_geoms_.clear();
        std::array<int, 4> couple_geom_idx{-1, -1, -1, -1}; // index into pic_hit_geoms_ for Pic #31..34
        std::uint8_t exported_skill_slots_mask = 0u;        // bits 0..4 for Pic #10..14
        if (JS_IsArray(pch)) {
            const int np = get_int_atom(pch, atoms_.length, 0);
            for (int i = 0; i < np; ++i) {
                JSValue sp = JS_GetPropertyUint32(ctx_, pch, static_cast<std::uint32_t>(i));
                if (!JS_IsObject(sp)) {
                    JS_FreeValue(ctx_, sp);
                    continue;
                }
                const int pid = get_int_atom(sp, atoms_._pictureId, 0);
                if (pid <= 0 || !get_bool_atom(sp, atoms_.visible, false)) {
                    JS_FreeValue(ctx_, sp);
                    continue;
                }
                const double pic_opacity = get_num_atom(sp, atoms_.opacity, 0.0);
                const double pic_walpha = get_num_atom(sp, atoms_.worldAlpha, 1.0);
                if (pic_opacity < 1.0 || pic_walpha <= 0.0) {
                    JS_FreeValue(ctx_, sp);
                    continue;
                }
                // Map004/Map146 Diary_Judgment Pic #19/#20 (opacity=1) have P_CALL_CE bindings to
                // CE0301/CE0302 with no branch for Var[47]==19/20; excluding them prevents dead
                // D-pad focus and keeps #20's [A] badge off right arrow Pic #15 (>).
                // Do NOT filter opacity=1 hit zones in other modes (e.g. SleepDrag Pic #25..28).
                if (out_state.gameplay_mode == MvGameplayMode::DiaryScreen &&
                    (pid == 19 || pid == 20) && pic_opacity <= 2.0) {
                    JS_FreeValue(ctx_, sp);
                    continue;
                }
                const bool opaque_enough = (pic_opacity >= 128.0 && pic_walpha >= 0.5);

                bool has_click = false;
                bool has_hover = false;
                bool has_right_click = false;
                if (!pcc_disabled && JS_IsArray(cid_arr)) {
                    JSValue triggers =
                        JS_GetPropertyUint32(ctx_, cid_arr, static_cast<std::uint32_t>(pid));
                    if (JS_IsArray(triggers)) {
                        const int nt = std::min(get_int_atom(triggers, atoms_.length, 0), 16);
                        for (int t = 1; t < nt; ++t) {
                            JSValue tv = JS_GetPropertyUint32(ctx_, triggers,
                                                              static_cast<std::uint32_t>(t));
                            const bool on = (JS_ToBool(ctx_, tv) > 0);
                            JS_FreeValue(ctx_, tv);
                            if (!on) continue;
                            if (t == 4 || t == 5 || t == 11) has_hover = true;
                            else {
                                has_click = true;
                                if (t == 2) has_right_click = true;
                            }
                        }
                    }
                    JS_FreeValue(ctx_, triggers);
                }
                if (pid >= 10 && pid <= 14 && (has_click || has_hover)) {
                    exported_skill_slots_mask |= static_cast<std::uint8_t>(1u << (pid - 10));
                }

                // PictureDrag read-only inspection
                bool is_draggable = false;
                bool allow_x = true;
                bool allow_y = true;
                const bool is_dragging = get_bool_atom(sp, atoms_._isDragging, false);
                if (opaque_enough && !pcc_disabled && JS_IsArray(did_arr)) {
                    JSValue dobj =
                        JS_GetPropertyUint32(ctx_, did_arr, static_cast<std::uint32_t>(pid));
                    if (JS_IsObject(dobj)) {
                        is_draggable = true;
                        JSValue drv = JS_GetProperty(ctx_, dobj, atoms_.dRestriction);
                        const std::string dr = js_to_std_string(ctx_, drv);
                        JS_FreeValue(ctx_, drv);
                        if (dr == "X") {
                            allow_x = true;
                            allow_y = false;
                        } else if (dr == "Y") {
                            allow_x = false;
                            allow_y = true;
                        } else {
                            allow_x = true;
                            allow_y = true;
                        }
                    }
                    JS_FreeValue(ctx_, dobj);
                }

                // Cached 2-bit URL flags on Bitmap (bit0=computed, bit1=tutorial, bit2=map_arrow)
                // avoids per-frame std::string heap allocation and substring scanning!
                int url_flags = 0;
                if (opaque_enough) {
                    JSValue bmp = JS_GetProperty(ctx_, sp, atoms_._bitmap);
                    if (JS_IsObject(bmp)) {
                        url_flags = get_int_atom(bmp, atoms_._winterPicUrlFlags, 0);
                        if (url_flags == 0) {
                            JSValue uv = JS_GetProperty(ctx_, bmp, atoms_._url);
                            if (JS_IsString(uv)) {
                                std::size_t ulen = 0u;
                                const char* ustr = JS_ToCStringLen(ctx_, &ulen, uv);
                                url_flags = 1;
                                if (ustr && ulen > 0u) {
                                    const std::string_view sv(ustr, ulen);
                                    if (ascii_contains_ci_local(sv, "tutorial")) url_flags |= 2;
                                    if (ascii_contains_ci_local(sv, "map_arrow")) url_flags |= 4;
                                }
                                if (ustr) JS_FreeCString(ctx_, ustr);
                                JS_SetProperty(ctx_, bmp, atoms_._winterPicUrlFlags,
                                               JS_NewInt32(ctx_, url_flags));
                            }
                            JS_FreeValue(ctx_, uv);
                        }
                    }
                    JS_FreeValue(ctx_, bmp);
                }
                if ((url_flags & 2) != 0) {
                    out_state.is_tutorial_overlay_active = true;
                }
                const bool is_hub_nav_arrow =
                    (opaque_enough && map_id == 10 &&
                     out_state.gameplay_mode == MvGameplayMode::NormalHub && !pcc_disabled &&
                     pid >= 64 && pid <= 67 && ((url_flags & 4) != 0));
                const bool is_skill_holder_slot =
                    (opaque_enough && skill_holder_active && pid >= 10 && pid <= 14 &&
                     read_var(276 + (pid - 10)) != 0 && read_var(116 + (pid - 10)) != 1);
                const bool is_gauge_pic = (opaque_enough && pid == 16);
                const bool is_campfire_bubble = (opaque_enough && map_id == 114 && pid == 23);

                if (!has_click && !has_hover && !is_draggable && !is_dragging &&
                    !is_hub_nav_arrow && !is_skill_holder_slot && !is_gauge_pic &&
                    !is_campfire_bubble) {
                    JS_FreeValue(ctx_, sp);
                    continue;
                }

                // Extract tight pixel bounding box projected to 745x400 logical canvas space.
                JSValue tex = JS_GetProperty(ctx_, sp, atoms_.texture);
                JSValue frm = JS_IsObject(tex) ? JS_GetProperty(ctx_, tex, atoms_.frame) : JS_UNDEFINED;
                const float fx = static_cast<float>(get_num_atom(frm, atoms_.x, 0.0));
                const float fy = static_cast<float>(get_num_atom(frm, atoms_.y, 0.0));
                const float fw = static_cast<float>(get_num_atom(frm, atoms_.width, 0.0));
                const float fh = static_cast<float>(get_num_atom(frm, atoms_.height, 0.0));
                JS_FreeValue(ctx_, frm);

                const MvCanvas2D* canvas = nullptr;
                if (JS_IsObject(tex)) {
                    JSValue bt = JS_GetProperty(ctx_, tex, atoms_.baseTexture);
                    if (JS_IsObject(bt)) {
                        JSValue src = JS_GetProperty(ctx_, bt, atoms_.source);
                        const SurfaceId sid = surface_id_from_js(src);
                        if (sid != 0u) canvas = find_surface(sid);
                        JS_FreeValue(ctx_, src);
                    }
                    JS_FreeValue(ctx_, bt);
                }
                JS_FreeValue(ctx_, tex);

                if (fw > 0.0f && fh > 0.0f) {
                    float ix0 = fx;
                    float iy0 = fy;
                    float ix1 = fx + fw;
                    float iy1 = fy + fh;
                    if (canvas) {
                        const MvDirtyRect nb = canvas->non_empty_bounds();
                        if (!nb.empty()) {
                            const float tx0 = std::max(fx, static_cast<float>(nb.x));
                            const float ty0 = std::max(fy, static_cast<float>(nb.y));
                            const float tx1 = std::min(fx + fw, static_cast<float>(nb.x + nb.w));
                            const float ty1 = std::min(fy + fh, static_cast<float>(nb.y + nb.h));
                            if (tx1 > tx0 && ty1 > ty0) {
                                ix0 = tx0;
                                iy0 = ty0;
                                ix1 = tx1;
                                iy1 = ty1;
                            }
                        }
                    }

                    JSValue anc = JS_GetProperty(ctx_, sp, atoms_.anchor);
                    const float ax = static_cast<float>(get_num_atom(anc, atoms_.x, 0.0));
                    const float ay = static_cast<float>(get_num_atom(anc, atoms_.y, 0.0));
                    JS_FreeValue(ctx_, anc);

                    JSValue wt = JS_GetProperty(ctx_, sp, atoms_.worldTransform);
                    const float ma = static_cast<float>(get_num_atom(wt, atoms_.a, 1.0));
                    const float mb = static_cast<float>(get_num_atom(wt, atoms_.b, 0.0));
                    const float mc = static_cast<float>(get_num_atom(wt, atoms_.c, 0.0));
                    const float md = static_cast<float>(get_num_atom(wt, atoms_.d, 1.0));
                    const float mtx = static_cast<float>(get_num_atom(wt, atoms_.tx, 0.0));
                    const float mty = static_cast<float>(get_num_atom(wt, atoms_.ty, 0.0));
                    JS_FreeValue(ctx_, wt);

                    const float lx0 = -ax * fw + (ix0 - fx);
                    const float ly0 = -ay * fh + (iy0 - fy);
                    const float lx1 = -ax * fw + (ix1 - fx);
                    const float ly1 = -ay * fh + (iy1 - fy);
                    const float cx[4] = {
                        ma * lx0 + mc * ly0 + mtx,
                        ma * lx1 + mc * ly0 + mtx,
                        ma * lx1 + mc * ly1 + mtx,
                        ma * lx0 + mc * ly1 + mtx,
                    };
                    const float cy[4] = {
                        mb * lx0 + md * ly0 + mty,
                        mb * lx1 + md * ly0 + mty,
                        mb * lx1 + md * ly1 + mty,
                        mb * lx0 + md * ly1 + mty,
                    };
                    const float rx0 = std::clamp(std::min({cx[0], cx[1], cx[2], cx[3]}),
                                                 0.0f, static_cast<float>(kMvLogicalW));
                    const float ry0 = std::clamp(std::min({cy[0], cy[1], cy[2], cy[3]}),
                                                 0.0f, static_cast<float>(kMvLogicalH));
                    const float rx1 = std::clamp(std::max({cx[0], cx[1], cx[2], cx[3]}),
                                                 0.0f, static_cast<float>(kMvLogicalW));
                    const float ry1 = std::clamp(std::max({cy[0], cy[1], cy[2], cy[3]}),
                                                 0.0f, static_cast<float>(kMvLogicalH));
                    if (rx1 - rx0 >= 1.0f && ry1 - ry0 >= 1.0f) {
                        const rhi::RectF rc{rx0, ry0, rx1 - rx0, ry1 - ry0};
                        if (is_gauge_pic) {
                            out_state.gauge_rect = rc;
                        }
                        if (is_campfire_bubble) {
                            out_state.campfire_start_rect = rhi::RectF{
                                rc.x, rc.y, std::max(rc.w, 156.0f), std::max(rc.h, 88.0f)};
                        }
                        if (has_click || has_hover) {
                            const std::size_t target_idx = out_state.targets.size();
                            const std::size_t geom_idx = pic_hit_geoms_.size();
                            pic_hit_geoms_.push_back(PicHitGeom{
                                target_idx,
                                pid,
                                i,
                                canvas,
                                ma,
                                mb,
                                mc,
                                md,
                                mtx,
                                mty,
                                ax,
                                ay,
                                fx,
                                fy,
                                fw,
                                fh,
                                rc,
                                true,
                            });
                            if (pid >= 31 && pid <= 34) {
                                couple_geom_idx[static_cast<std::size_t>(pid - 31)] =
                                    static_cast<int>(geom_idx);
                            }
                            MvInteractiveTarget pcc_target{
                                pid,
                                rc,
                                has_click,
                                has_hover,
                            };
                            pcc_target.has_right_click = has_right_click;
                            out_state.targets.push_back(pcc_target);
                        } else if (is_hub_nav_arrow || is_skill_holder_slot) {
                            // Export visible Map010 floating room arrows (Pic #64..67 -> -64..-67)
                            // and occupied CE0118 Skill Holder slots (Pic #10..14 -> -10..-14).
                            out_state.targets.push_back(MvInteractiveTarget{
                                -pid,
                                rc,
                                true,
                                true,
                            });
                            if (is_skill_holder_slot) {
                                exported_skill_slots_mask |=
                                    static_cast<std::uint8_t>(1u << (pid - 10));
                            }
                        }
                        if (is_draggable || is_dragging) {
                            out_state.is_picture_drag_active = true;
                            out_state.drag_targets.push_back(MvDragTarget{
                                pid,
                                rc,
                                allow_x,
                                allow_y,
                                is_dragging,
                            });
                        }
                    }
                }
                JS_FreeValue(ctx_, sp);
            }
        }
        // Async Core 1 PNG decode fallback for CE0118 Skill Holder slots (Pic #10..14 -> -10..-14):
        // while CE0122 has already shown $gameScreen._pictures[10..14] and set Var[276..280] != 0
        // (with Var[116..120] != 1) but Sprite_Picture frame is still 0x0 during decode, emit
        // the exact fixed CE0118 rect {179 + 33*i, 363, 32, 32} so -10..-14 never drops out.
        if (skill_holder_active && exported_skill_slots_mask != 0x1Fu && JS_IsObject(gscr)) {
            JSValue gs_pics = JS_GetProperty(ctx_, gscr, atoms_._pictures);
            if (JS_IsArray(gs_pics)) {
                for (int slot = 0; slot < 5; ++slot) {
                    if ((exported_skill_slots_mask & static_cast<std::uint8_t>(1u << slot)) != 0u) {
                        continue;
                    }
                    if (read_var(276 + slot) == 0 || read_var(116 + slot) == 1) continue;
                    const int pid = 10 + slot;
                    if (!pcc_disabled && JS_IsArray(cid_arr)) {
                        JSValue tr =
                            JS_GetPropertyUint32(ctx_, cid_arr, static_cast<std::uint32_t>(pid));
                        bool has_pcc = false;
                        if (JS_IsArray(tr)) {
                            const int nt = std::min(get_int_atom(tr, atoms_.length, 0), 16);
                            for (int t = 1; t < nt; ++t) {
                                JSValue tv = JS_GetPropertyUint32(ctx_, tr,
                                                                  static_cast<std::uint32_t>(t));
                                const bool on = (JS_ToBool(ctx_, tv) > 0);
                                JS_FreeValue(ctx_, tv);
                                if (on) {
                                    has_pcc = true;
                                    break;
                                }
                            }
                        }
                        JS_FreeValue(ctx_, tr);
                        if (has_pcc) continue;
                    }
                    JSValue pic_obj =
                        JS_GetPropertyUint32(ctx_, gs_pics, static_cast<std::uint32_t>(pid));
                    const bool pic_ready =
                        JS_IsObject(pic_obj) &&
                        get_num_atom(pic_obj, atoms_._opacity, 255.0) >= 128.0;
                    JS_FreeValue(ctx_, pic_obj);
                    if (!pic_ready) continue;
                    out_state.targets.push_back(MvInteractiveTarget{
                        -pid,
                        rhi::RectF{179.0f + 33.0f * static_cast<float>(slot), 363.0f, 32.0f, 32.0f},
                        true,
                        true,
                    });
                }
            }
            JS_FreeValue(ctx_, gs_pics);
        }
        JS_FreeValue(ctx_, pch);
        JS_FreeValue(ctx_, pcont);
        JS_FreeValue(ctx_, spr);
        JS_FreeValue(ctx_, did_arr);
        JS_FreeValue(ctx_, cid_arr);
        JS_FreeValue(ctx_, gscr);

        // Universal opaque + unoccluded hit-point resolution for ALL exported P_CALL_CE pictures,
        // followed by active H-scene couple merging (active heroine Pic #31..33 + protagonist Pic #34).
        const bool is_hscene_couple_mode =
            (out_state.gameplay_mode == MvGameplayMode::HSceneGauge && !out_state.is_position_swap);
        int active_h_pic = 0;
        if (is_hscene_couple_mode) {
            const int v281 = read_var(281);
            if (v281 > 0) {
                for (int slot = 0; slot < 3; ++slot) {
                    if (couple_geom_idx[static_cast<std::size_t>(slot)] >= 0 &&
                        v281 == read_var(262 + slot)) {
                        active_h_pic = 31 + slot;
                        break;
                    }
                }
                if (active_h_pic == 0) {
                    for (int slot = 0; slot < 3; ++slot) {
                        if (v281 == read_var(262 + slot)) {
                            active_h_pic = 31 + slot;
                            break;
                        }
                    }
                }
            }
        }
        resolve_all_pcc_hit_points(out_state.targets, pic_hit_geoms_,
                                   is_hscene_couple_mode, active_h_pic);
        if (is_hscene_couple_mode) {
            merge_active_h_couple(out_state, active_h_pic, pic_hit_geoms_, couple_geom_idx);
        }
        pic_hit_geoms_.clear();

        // 5. Parallel map hover hotspots (Winter Memories stores TouchInput.mouseX in Var[39],
        //    TouchInput.mouseY in Var[40] across 16 maps including Map010/Map017/Map018/etc.).
        //    NOTE: Sw[7] (`pcc_disabled`) disables PictureCallCommon, NOT map parallel events!
        if (!out_state.is_choice_or_menu && !out_state.has_closing_modal_window &&
            !out_state.is_message_busy && !out_state.has_blocking_message_window &&
            JS_IsObject(gmap)) {
            auto append_sec5_targets = [&](const std::vector<MvInteractiveTarget>& raw) {
                const int current_h_spot = out_state.is_position_swap ? read_var(282) : 0;
                int next_id = -100;
                for (const MvInteractiveTarget& cand : raw) {
                    if (current_h_spot > 0 && cand.id == current_h_spot) {
                        continue;
                    }
                    const rhi::RectF& rc = cand.rect;
                    bool dup = false;
                    const float rcx = rc.x + rc.w * 0.5f;
                    const float rcy = rc.y + rc.h * 0.5f;
                    for (const auto& t : out_state.targets) {
                        if (t.id <= -64 && t.id >= -67) {
                            const float tcx = t.rect.x + t.rect.w * 0.5f;
                            const float tcy = t.rect.y + t.rect.h * 0.5f;
                            if ((tcx >= rc.x - 10.0f && tcx <= rc.x + rc.w + 10.0f &&
                                 tcy >= rc.y - 10.0f && tcy <= rc.y + rc.h + 10.0f) ||
                                (std::fabs(tcx - rcx) < 20.0f && std::fabs(tcy - rcy) < 20.0f)) {
                                dup = true;
                                break;
                            }
                        } else if (t.id < 0 &&
                                   std::fabs(t.rect.x - rc.x) < 1.0f &&
                                   std::fabs(t.rect.y - rc.y) < 1.0f &&
                                   std::fabs(t.rect.w - rc.w) < 1.0f &&
                                   std::fabs(t.rect.h - rc.h) < 1.0f) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) {
                        out_state.targets.push_back(MvInteractiveTarget{
                            next_id--,
                            rc,
                            true,
                            true,
                        });
                    }
                }
            };

            const int hs_gen = get_int_atom(global, atoms_.__winterHotspotGen, 0);
            if (hs_gen > 0 && map_id == sec5_cache_map_id_ && hs_gen == sec5_cache_gen_) {
                append_sec5_targets(sec5_cached_raw_targets_);
            } else {
                JSValue party_obj = JS_GetProperty(ctx_, global, atoms_.gameParty);
                JSValue party_items = JS_IsObject(party_obj)
                                          ? JS_GetProperty(ctx_, party_obj, atoms_._items)
                                          : JS_UNDEFINED;
                auto read_party_has_item = [&](int item_id) noexcept -> bool {
                    if (item_id <= 0 || !JS_IsObject(party_items)) return false;
                    JSValue v =
                        JS_GetPropertyUint32(ctx_, party_items, static_cast<std::uint32_t>(item_id));
                    const bool has = (js_to_i32(ctx_, v, 0) > 0);
                    JS_FreeValue(ctx_, v);
                    return has;
                };

                JSValue evs = JS_GetProperty(ctx_, gmap, atoms_._events);
                std::vector<MvInteractiveTarget> fresh_raw;
                if (JS_IsArray(evs)) {
                    const int ne = get_int_atom(evs, atoms_.length, 0);
                    if (map_id != hotspot_cache_map_id_) {
                        hotspot_cache_map_id_ = map_id;
                        hotspot_cache_.clear();
                        parallel_capable_event_indices_.clear();
                        for (int ei = 1; ei < ne; ++ei) {
                            JSValue ev =
                                JS_GetPropertyUint32(ctx_, evs, static_cast<std::uint32_t>(ei));
                            if (!JS_IsObject(ev)) {
                                JS_FreeValue(ctx_, ev);
                                continue;
                            }
                            JSValue efn = JS_GetProperty(ctx_, ev, atoms_.event);
                            JSValue dev = JS_IsFunction(ctx_, efn)
                                              ? JS_Call(ctx_, efn, ev, 0, nullptr)
                                              : JS_UNDEFINED;
                            JS_FreeValue(ctx_, efn);
                            if (JS_IsException(dev)) {
                                JS_FreeValue(ctx_, JS_GetException(ctx_));
                                JS_FreeValue(ctx_, dev);
                                JS_FreeValue(ctx_, ev);
                                continue;
                            }
                            bool has_par_page = false;
                            if (JS_IsObject(dev)) {
                                JSValue pgs = JS_GetProperty(ctx_, dev, atoms_.pages);
                                if (JS_IsArray(pgs)) {
                                    const int npg = get_int_atom(pgs, atoms_.length, 0);
                                    for (int pi = 0; pi < npg; ++pi) {
                                        JSValue pg0 = JS_GetPropertyUint32(
                                            ctx_, pgs, static_cast<std::uint32_t>(pi));
                                        if (JS_IsObject(pg0) &&
                                            get_int_atom(pg0, atoms_.trigger, -1) == 4) {
                                            has_par_page = true;
                                            JS_FreeValue(ctx_, pg0);
                                            break;
                                        }
                                        JS_FreeValue(ctx_, pg0);
                                    }
                                }
                                JS_FreeValue(ctx_, pgs);
                            }
                            if (has_par_page) parallel_capable_event_indices_.push_back(ei);
                            JS_FreeValue(ctx_, dev);
                            JS_FreeValue(ctx_, ev);
                        }
                    }

                    struct CondFrame {
                        int indent = 0;
                        bool active = true;
                        bool branch_taken = false;
                        bool has_min_x = false;
                        bool has_max_x = false;
                        bool has_min_y = false;
                        bool has_max_y = false;
                        int min_x = 0;
                        int max_x = kMvLogicalW;
                        int min_y = 0;
                        int max_y = kMvLogicalH;
                        bool emitted = false;
                        int emitted_index = -1;
                    };
                    std::vector<CondFrame> stack;
                    stack.reserve(16u);

                    for (int ei : parallel_capable_event_indices_) {
                        if (ei <= 0 || ei >= ne) continue;
                        JSValue ev =
                            JS_GetPropertyUint32(ctx_, evs, static_cast<std::uint32_t>(ei));
                        if (!JS_IsObject(ev) || get_bool_atom(ev, atoms_._erased, false)) {
                            JS_FreeValue(ctx_, ev);
                            continue;
                        }
                        const int pg_idx = get_int_atom(ev, atoms_._pageIndex, -1);
                        if (pg_idx < 0) {
                            JS_FreeValue(ctx_, ev);
                            continue;
                        }
                        // Fast skip non-parallel active page WITHOUT JS_Call(ev.page)!
                        {
                            JSValue trig_v = JS_GetProperty(ctx_, ev, atoms_._trigger);
                            const bool has_trig = JS_IsNumber(trig_v);
                            const int trig_i = has_trig ? js_to_i32(ctx_, trig_v, -1) : -1;
                            JS_FreeValue(ctx_, trig_v);
                            if (has_trig && trig_i != 4) {
                                JS_FreeValue(ctx_, ev);
                                continue;
                            }
                        }

                        const CompiledParallelHotspotPage* compiled = nullptr;
                        for (const auto& entry : hotspot_cache_) {
                            if (entry.event_index == ei && entry.page_index == pg_idx) {
                                compiled = &entry;
                                break;
                            }
                        }
                        if (!compiled) {
                            JSValue pfn = JS_GetProperty(ctx_, ev, atoms_.page);
                            JSValue pg = JS_IsFunction(ctx_, pfn)
                                             ? JS_Call(ctx_, pfn, ev, 0, nullptr)
                                             : JS_UNDEFINED;
                            JS_FreeValue(ctx_, pfn);
                            if (JS_IsException(pg)) {
                                JS_FreeValue(ctx_, JS_GetException(ctx_));
                                JS_FreeValue(ctx_, pg);
                                JS_FreeValue(ctx_, ev);
                                continue;
                            }
                            if (!JS_IsObject(pg) || get_int_atom(pg, atoms_.trigger, -1) != 4) {
                                JS_FreeValue(ctx_, pg);
                                JS_FreeValue(ctx_, ev);
                                continue;
                            }

                            CompiledParallelHotspotPage built{};
                            built.event_index = ei;
                            built.page_index = pg_idx;
                            built.page_ptr = JS_VALUE_GET_PTR(pg);
                            JSValue cmd_list = JS_GetProperty(ctx_, pg, atoms_.list);
                            if (JS_IsArray(cmd_list)) {
                                const int nc = get_int_atom(cmd_list, atoms_.length, 0);
                                built.ops.reserve(static_cast<std::size_t>(std::min(nc, 256)));
                                for (int ci = 0; ci < nc; ++ci) {
                                    JSValue cmd = JS_GetPropertyUint32(
                                        ctx_, cmd_list, static_cast<std::uint32_t>(ci));
                                    if (!JS_IsObject(cmd)) {
                                        JS_FreeValue(ctx_, cmd);
                                        continue;
                                    }
                                    const int code = get_int_atom(cmd, atoms_.code, 0);
                                    if (code == 122) {
                                        JSValue params =
                                            JS_GetProperty(ctx_, cmd, atoms_.parameters);
                                        if (JS_IsArray(params)) {
                                            JSValue p0 = JS_GetPropertyUint32(ctx_, params, 0u);
                                            JSValue p1 = JS_GetPropertyUint32(ctx_, params, 1u);
                                            JSValue p2 = JS_GetPropertyUint32(ctx_, params, 2u);
                                            JSValue p3 = JS_GetPropertyUint32(ctx_, params, 3u);
                                            JSValue p4 = JS_GetPropertyUint32(ctx_, params, 4u);
                                            const int v0 = js_to_i32(ctx_, p0, 0);
                                            const int v1 = js_to_i32(ctx_, p1, 0);
                                            const int vop = js_to_i32(ctx_, p2, -1);
                                            const int otype = js_to_i32(ctx_, p3, -1);
                                            const int sval = js_to_i32(ctx_, p4, 0);
                                            JS_FreeValue(ctx_, p0);
                                            JS_FreeValue(ctx_, p1);
                                            JS_FreeValue(ctx_, p2);
                                            JS_FreeValue(ctx_, p3);
                                            JS_FreeValue(ctx_, p4);
                                            if (v0 == 42 && v1 == 42 && vop == 0 && otype == 0 &&
                                                sval > 0) {
                                                HotspotOp op{};
                                                op.kind = HotspotOp::Kind::SetSpotVar;
                                                op.indent = static_cast<std::int16_t>(
                                                    get_int_atom(cmd, atoms_.indent, 0));
                                                op.rhs_val = sval;
                                                built.ops.push_back(op);
                                            }
                                        }
                                        JS_FreeValue(ctx_, params);
                                    } else if (code == 412 || code == 411 || code == 111) {
                                        HotspotOp op{};
                                        op.indent =
                                            static_cast<std::int16_t>(get_int_atom(cmd, atoms_.indent, 0));
                                        if (code == 412) {
                                            op.kind = HotspotOp::Kind::EndIf;
                                        } else if (code == 411) {
                                            op.kind = HotspotOp::Kind::Else;
                                        } else {
                                            op.kind = HotspotOp::Kind::AlwaysFalse;
                                            JSValue params =
                                                JS_GetProperty(ctx_, cmd, atoms_.parameters);
                                            if (JS_IsArray(params)) {
                                                JSValue p0 = JS_GetPropertyUint32(ctx_, params, 0u);
                                                const int ctype = js_to_i32(ctx_, p0, -1);
                                                JS_FreeValue(ctx_, p0);
                                                if (ctype == 0) {
                                                    JSValue p1 = JS_GetPropertyUint32(ctx_, params, 1u);
                                                    JSValue p2 = JS_GetPropertyUint32(ctx_, params, 2u);
                                                    op.kind = HotspotOp::Kind::SwitchCond;
                                                    op.id_a =
                                                        static_cast<std::int16_t>(js_to_i32(ctx_, p1, 0));
                                                    op.rhs_kind = static_cast<std::int8_t>(
                                                        js_to_i32(ctx_, p2, 0) == 0 ? 1 : 0);
                                                    JS_FreeValue(ctx_, p1);
                                                    JS_FreeValue(ctx_, p2);
                                                } else if (ctype == 1) {
                                                    JSValue p1 = JS_GetPropertyUint32(ctx_, params, 1u);
                                                    JSValue p2 = JS_GetPropertyUint32(ctx_, params, 2u);
                                                    JSValue p3 = JS_GetPropertyUint32(ctx_, params, 3u);
                                                    JSValue p4 = JS_GetPropertyUint32(ctx_, params, 4u);
                                                    const int vid = js_to_i32(ctx_, p1, 0);
                                                    const int rhs_kind = js_to_i32(ctx_, p2, 0);
                                                    const int rhs_raw = js_to_i32(ctx_, p3, 0);
                                                    const int cmp_op = js_to_i32(ctx_, p4, 0);
                                                    JS_FreeValue(ctx_, p1);
                                                    JS_FreeValue(ctx_, p2);
                                                    JS_FreeValue(ctx_, p3);
                                                    JS_FreeValue(ctx_, p4);
                                                    op.id_a = static_cast<std::int16_t>(vid);
                                                    op.rhs_kind = static_cast<std::int8_t>(rhs_kind);
                                                    op.rhs_val = rhs_raw;
                                                    op.cmp_op = static_cast<std::int8_t>(cmp_op);
                                                    if ((vid == 39 || vid == 40) && rhs_kind == 0 &&
                                                        (cmp_op == 1 || cmp_op == 2 ||
                                                         cmp_op == 3 || cmp_op == 4)) {
                                                        op.kind = HotspotOp::Kind::BoundsVar;
                                                        built.has_hover_bounds = true;
                                                    } else {
                                                        op.kind = HotspotOp::Kind::VarCond;
                                                    }
                                                } else if (ctype == 8) {
                                                    JSValue p1 = JS_GetPropertyUint32(ctx_, params, 1u);
                                                    op.kind = HotspotOp::Kind::HasItem;
                                                    op.id_a =
                                                        static_cast<std::int16_t>(js_to_i32(ctx_, p1, 0));
                                                    JS_FreeValue(ctx_, p1);
                                                }
                                            }
                                            JS_FreeValue(ctx_, params);
                                        }
                                        built.ops.push_back(op);
                                    }
                                    JS_FreeValue(ctx_, cmd);
                                }
                            }
                            JS_FreeValue(ctx_, cmd_list);
                            JS_FreeValue(ctx_, pg);
                            if (!built.has_hover_bounds) {
                                built.ops.clear();
                                built.ops.shrink_to_fit();
                            }
                            hotspot_cache_.push_back(std::move(built));
                            compiled = &hotspot_cache_.back();
                        }

                        if (compiled->has_hover_bounds) {
                            stack.clear();
                            for (const HotspotOp& op : compiled->ops) {
                                const int ind = op.indent;
                                if (op.kind == HotspotOp::Kind::EndIf) {
                                    while (!stack.empty() && stack.back().indent >= ind) {
                                        stack.pop_back();
                                    }
                                } else if (op.kind == HotspotOp::Kind::Else) {
                                    while (!stack.empty() && stack.back().indent > ind) {
                                        stack.pop_back();
                                    }
                                    if (!stack.empty() && stack.back().indent == ind) {
                                        const bool parent_ok =
                                            (stack.size() < 2u) || stack[stack.size() - 2u].active;
                                        stack.back().active = parent_ok && !stack.back().branch_taken;
                                    }
                                } else if (op.kind == HotspotOp::Kind::SetSpotVar) {
                                    while (!stack.empty() && stack.back().indent >= ind) {
                                        stack.pop_back();
                                    }
                                    if (!stack.empty() && stack.back().active &&
                                        stack.back().emitted_index >= 0 &&
                                        stack.back().emitted_index <
                                            static_cast<int>(fresh_raw.size()) &&
                                        fresh_raw[static_cast<std::size_t>(
                                                      stack.back().emitted_index)]
                                                .id == 0) {
                                        fresh_raw[static_cast<std::size_t>(
                                                      stack.back().emitted_index)]
                                            .id = op.rhs_val;
                                    }
                                } else {
                                    while (!stack.empty() && stack.back().indent >= ind) {
                                        stack.pop_back();
                                    }
                                    CondFrame cf{};
                                    cf.indent = ind;
                                    if (!stack.empty()) {
                                        const CondFrame& p = stack.back();
                                        cf.active = p.active;
                                        cf.has_min_x = p.has_min_x; cf.min_x = p.min_x;
                                        cf.has_max_x = p.has_max_x; cf.max_x = p.max_x;
                                        cf.has_min_y = p.has_min_y; cf.min_y = p.min_y;
                                        cf.has_max_y = p.has_max_y; cf.max_y = p.max_y;
                                        cf.emitted = p.emitted;
                                        cf.emitted_index = p.emitted_index;
                                    }
                                    if (cf.active) {
                                        if (op.kind == HotspotOp::Kind::SwitchCond) {
                                            const bool want_on = (op.rhs_kind != 0);
                                            cf.branch_taken = (read_switch(op.id_a) == want_on);
                                            cf.active = cf.branch_taken;
                                        } else if (op.kind == HotspotOp::Kind::HasItem) {
                                            const bool has_it = read_party_has_item(op.id_a);
                                            cf.branch_taken = has_it;
                                            cf.active = has_it;
                                        } else if (op.kind == HotspotOp::Kind::BoundsVar) {
                                            cf.branch_taken = true;
                                            cf.active = true;
                                            if (op.id_a == 39) {
                                                if (op.cmp_op == 1 || op.cmp_op == 3) {
                                                    const int v =
                                                        (op.cmp_op == 3) ? (op.rhs_val + 1) : op.rhs_val;
                                                    cf.min_x = cf.has_min_x ? std::max(cf.min_x, v) : v;
                                                    cf.has_min_x = true;
                                                } else {
                                                    const int v =
                                                        (op.cmp_op == 4) ? (op.rhs_val - 1) : op.rhs_val;
                                                    cf.max_x = cf.has_max_x ? std::min(cf.max_x, v) : v;
                                                    cf.has_max_x = true;
                                                }
                                            } else {
                                                if (op.cmp_op == 1 || op.cmp_op == 3) {
                                                    const int v =
                                                        (op.cmp_op == 3) ? (op.rhs_val + 1) : op.rhs_val;
                                                    cf.min_y = cf.has_min_y ? std::max(cf.min_y, v) : v;
                                                    cf.has_min_y = true;
                                                } else {
                                                    const int v =
                                                        (op.cmp_op == 4) ? (op.rhs_val - 1) : op.rhs_val;
                                                    cf.max_y = cf.has_max_y ? std::min(cf.max_y, v) : v;
                                                    cf.has_max_y = true;
                                                }
                                            }
                                            if (!cf.emitted && cf.has_min_x && cf.has_max_x &&
                                                cf.has_min_y && cf.has_max_y) {
                                                const float rx0 = static_cast<float>(
                                                    std::clamp(cf.min_x, 0, kMvLogicalW));
                                                const float ry0 = static_cast<float>(
                                                    std::clamp(cf.min_y, 0, kMvLogicalH));
                                                const float rx1 = static_cast<float>(
                                                    std::clamp(cf.max_x, 0, kMvLogicalW));
                                                const float ry1 = static_cast<float>(
                                                    std::clamp(cf.max_y, 0, kMvLogicalH));
                                                if (rx1 - rx0 >= 4.0f && ry1 - ry0 >= 4.0f) {
                                                    cf.emitted_index =
                                                        static_cast<int>(fresh_raw.size());
                                                    fresh_raw.push_back(MvInteractiveTarget{
                                                        0,
                                                        rhi::RectF{rx0, ry0, rx1 - rx0, ry1 - ry0},
                                                        true,
                                                        true,
                                                    });
                                                }
                                                cf.emitted = true;
                                            }
                                        } else if (op.kind == HotspotOp::Kind::VarCond) {
                                            const int lhs = read_var(op.id_a);
                                            const int rhs = (op.rhs_kind == 0) ? op.rhs_val
                                                                               : read_var(op.rhs_val);
                                            bool cond = false;
                                            switch (op.cmp_op) {
                                            case 0: cond = (lhs == rhs); break;
                                            case 1: cond = (lhs >= rhs); break;
                                            case 2: cond = (lhs <= rhs); break;
                                            case 3: cond = (lhs > rhs); break;
                                            case 4: cond = (lhs < rhs); break;
                                            case 5: cond = (lhs != rhs); break;
                                            default: break;
                                            }
                                            cf.branch_taken = cond;
                                            cf.active = cond;
                                        } else {
                                            cf.branch_taken = false;
                                            cf.active = false;
                                        }
                                    }
                                    stack.push_back(cf);
                                }
                            }
                        }
                        JS_FreeValue(ctx_, ev);
                    }
                }
                JS_FreeValue(ctx_, evs);
                JS_FreeValue(ctx_, party_items);
                JS_FreeValue(ctx_, party_obj);

                append_sec5_targets(fresh_raw);
                if (hs_gen > 0) {
                    sec5_cache_map_id_ = map_id;
                    sec5_cache_gen_ = hs_gen;
                    sec5_cached_raw_targets_ = std::move(fresh_raw);
                }
            }
        }
    }
    JS_FreeValue(ctx_, gmap);
    JS_FreeValue(ctx_, scene);
    JS_FreeValue(ctx_, sm);
    JS_FreeValue(ctx_, var_data);
    JS_FreeValue(ctx_, vars_obj);
    JS_FreeValue(ctx_, sw_data);
    JS_FreeValue(ctx_, switches_obj);
    JS_FreeValue(ctx_, global);
}

// ============================================================================
// Static QuickJS C Bindings (`globalThis.__winter.*`)
// ============================================================================

JSValue MvPixiBridge::js_canvas_create(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    const int w = (argc > 0) ? js_to_i32(ctx, argv[0], 1) : 1;
    const int h = (argc > 1) ? js_to_i32(ctx, argv[1], 1) : 1;
    return self->wrap_surface_object(self->create_surface(w, h));
}

JSValue MvPixiBridge::js_canvas_resize(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv, 0)) {
        c->resize(js_to_i32(ctx, argc > 1 ? argv[1] : JS_UNDEFINED, 1),
                  js_to_i32(ctx, argc > 2 ? argv[2] : JS_UNDEFINED, 1));
    }
    return JS_UNDEFINED;
}

JSValue MvPixiBridge::js_canvas_load_url(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    auto* c = get_canvas_arg(ctx, argc, argv, 0);
    const std::string url =
        resolve_image_url_alias((argc > 1) ? js_to_std_string(ctx, argv[1]) : std::string{});
    JSValue res = JS_NewObject(ctx);
    if (!c || url.empty()) {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        return res;
    }

    const bool is_data_url =
        (url.size() >= 5u && (url[0] == 'd' || url[0] == 'D') && (url[1] == 'a' || url[1] == 'A') &&
         (url[2] == 't' || url[2] == 'T') && (url[3] == 'a' || url[3] == 'A') && url[4] == ':');

    // Fast path: check Core 1 decoded RGBA ready cache first (zero PNG re-decode, zero-copy COW).
    if (!is_data_url) {
        self->maybe_prewarm_heroine_tachi(url);
        if (auto cached = self->decode_worker_.try_get_cached(url); cached && !cached->empty()) {
            const int w = cached->width;
            const int h = cached->height;
            c->assign_image_shared(std::move(cached));
            JS_SetPropertyStr(ctx, res, "ok", JS_TRUE);
            JS_SetPropertyStr(ctx, res, "fallback", JS_FALSE);
            JS_SetPropertyStr(ctx, res, "width", JS_NewInt32(ctx, w));
            JS_SetPropertyStr(ctx, res, "height", JS_NewInt32(ctx, h));
            return res;
        }
    }

    const std::uint64_t t_dec0 = now_monotonic_us();
    auto decoded = std::make_shared<vfs::RgbaImage>();
    std::string derr;
    bool loaded = false;
    if (is_data_url) {
        loaded = vfs::decode_data_url(url, *decoded, derr);
    } else if (self->vfs_) {
        loaded = vfs::load_image_from_vfs(*self->vfs_, url, *decoded, derr);
    }
    const std::uint64_t t_dec1 = now_monotonic_us();
    self->last_step_perf_.sync_decode_us += (t_dec1 >= t_dec0) ? (t_dec1 - t_dec0) : 0u;
    ++self->last_step_perf_.sync_decode_count;
    {
        const std::size_t n = std::min<std::size_t>(
            url.size(), sizeof(self->last_step_perf_.last_sync_url) - 1u);
        std::memcpy(self->last_step_perf_.last_sync_url, url.data(), n);
        self->last_step_perf_.last_sync_url[n] = '\0';
    }

    if (!loaded || decoded->empty()) {
        if (is_known_original_missing(url)) {
            ++self->known_missing_asset_count_;
        } else {
            ++self->missing_asset_count_;
            winter::log_warn("MvPixiBridge", "Missing/unreadable image fallback: %s (%s)",
                             url.c_str(), derr.c_str());
        }
        vfs::RgbaImage fallback{};
        fallback.width = 1;
        fallback.height = 1;
        fallback.rgba.assign(4u, 0u);
        c->assign_image(std::move(fallback));
        JS_SetPropertyStr(ctx, res, "ok", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "fallback", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "width", JS_NewInt32(ctx, 1));
        JS_SetPropertyStr(ctx, res, "height", JS_NewInt32(ctx, 1));
        return res;
    }

    const int w = decoded->width;
    const int h = decoded->height;
    if (!is_data_url && self->decode_worker_.is_running()) {
        self->decode_worker_.put_cached(url, decoded);
        c->assign_image_shared(std::move(decoded));
    } else {
        c->assign_image(std::move(*decoded));
    }
    JS_SetPropertyStr(ctx, res, "ok", JS_TRUE);
    JS_SetPropertyStr(ctx, res, "fallback", JS_FALSE);
    JS_SetPropertyStr(ctx, res, "width", JS_NewInt32(ctx, w));
    JS_SetPropertyStr(ctx, res, "height", JS_NewInt32(ctx, h));
    return res;
}

JSValue MvPixiBridge::js_canvas_load_url_async(JSContext* ctx, JSValueConst, int argc,
                                               JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    const SurfaceId sid = (argc > 0) ? js_to_surface_id(ctx, argv[0]) : 0u;
    auto* c = self->find_surface(sid);
    const std::string url =
        resolve_image_url_alias((argc > 1) ? js_to_std_string(ctx, argv[1]) : std::string{});
    JSValueConst cb = (argc > 2) ? argv[2] : JS_UNDEFINED;

    JSValue res = JS_NewObject(ctx);
    if (!c || url.empty()) {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "ready", JS_TRUE);
        return res;
    }

    const bool is_data_url =
        (url.size() >= 5u && (url[0] == 'd' || url[0] == 'D') && (url[1] == 'a' || url[1] == 'A') &&
         (url[2] == 't' || url[2] == 'T') && (url[3] == 'a' || url[3] == 'A') && url[4] == ':');

    if (is_data_url || !self->decode_worker_.is_running()) {
        JS_FreeValue(ctx, res);
        JSValue sync_res = js_canvas_load_url(ctx, JS_UNDEFINED, 2, argv);
        JS_SetPropertyStr(ctx, sync_res, "ready", JS_TRUE);
        return sync_res;
    }

    const std::uint64_t req_id = self->next_async_decode_id_++;
    self->maybe_prewarm_heroine_tachi(url);
    std::shared_ptr<const vfs::RgbaImage> cached;
    if (self->decode_worker_.enqueue_async(req_id, url, cached)) {
        const int w = cached ? cached->width : 1;
        const int h = cached ? cached->height : 1;
        if (cached && !cached->empty()) {
            c->assign_image_shared(std::move(cached));
        }
        JS_SetPropertyStr(ctx, res, "ok", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "ready", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "width", JS_NewInt32(ctx, w));
        JS_SetPropertyStr(ctx, res, "height", JS_NewInt32(ctx, h));
        return res;
    }

    self->pending_async_decodes_.emplace(
        req_id, PendingAsyncDecode{sid, url, JS_IsFunction(ctx, cb) ? JS_DupValue(ctx, cb) : JS_UNDEFINED});
    JS_SetPropertyStr(ctx, res, "ok", JS_TRUE);
    JS_SetPropertyStr(ctx, res, "ready", JS_FALSE);
    return res;
}

JSValue MvPixiBridge::js_canvas_save(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) c->save();
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_restore(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) c->restore();
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_set_alpha(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        c->set_global_alpha(static_cast<float>(js_to_f64(ctx, argc > 1 ? argv[1] : JS_UNDEFINED, 1.0)));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_set_gco(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc > 1) c->set_composite_op(js_to_std_string(ctx, argv[1]));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_set_transform(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc >= 7) {
            c->set_transform(static_cast<float>(js_to_f64(ctx, argv[1], 1.0)),
                             static_cast<float>(js_to_f64(ctx, argv[2], 0.0)),
                             static_cast<float>(js_to_f64(ctx, argv[3], 0.0)),
                             static_cast<float>(js_to_f64(ctx, argv[4], 1.0)),
                             static_cast<float>(js_to_f64(ctx, argv[5], 0.0)),
                             static_cast<float>(js_to_f64(ctx, argv[6], 0.0)));
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_set_fill_css(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc > 1) c->set_fill_color_css(js_to_std_string(ctx, argv[1]));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_set_fill_grad(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc >= 6) {
            CanvasGradient g{};
            g.x0 = static_cast<float>(js_to_f64(ctx, argv[1]));
            g.y0 = static_cast<float>(js_to_f64(ctx, argv[2]));
            g.x1 = static_cast<float>(js_to_f64(ctx, argv[3]));
            g.y1 = static_cast<float>(js_to_f64(ctx, argv[4]));
            if (JS_IsArray(argv[5])) {
                JSValue lval = JS_GetPropertyStr(ctx, argv[5], "length");
                const int n = js_to_i32(ctx, lval, 0);
                JS_FreeValue(ctx, lval);
                for (int i = 0; i < n; ++i) {
                    JSValue pair = JS_GetPropertyUint32(ctx, argv[5], static_cast<std::uint32_t>(i));
                    if (JS_IsArray(pair)) {
                        JSValue offv = JS_GetPropertyUint32(ctx, pair, 0u);
                        JSValue colv = JS_GetPropertyUint32(ctx, pair, 1u);
                        rhi::Color4 col{};
                        if (MvCanvas2D::parse_css_color(js_to_std_string(ctx, colv), col)) {
                            g.add_color_stop(static_cast<float>(js_to_f64(ctx, offv)), col);
                        }
                        JS_FreeValue(ctx, offv);
                        JS_FreeValue(ctx, colv);
                    }
                    JS_FreeValue(ctx, pair);
                }
            }
            c->set_fill_gradient(std::move(g));
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_set_stroke_css(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc > 1) c->set_stroke_color_css(js_to_std_string(ctx, argv[1]));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_set_line_width(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc > 1) c->set_line_width(static_cast<float>(js_to_f64(ctx, argv[1], 1.0)));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_set_font(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc > 1) c->set_font_css(js_to_std_string(ctx, argv[1]));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_set_align(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc > 1) c->set_text_align(js_to_std_string(ctx, argv[1]));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_set_baseline(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc > 1) c->set_text_baseline(js_to_std_string(ctx, argv[1]));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_clear_rect(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc >= 5) {
            c->clear_rect(static_cast<float>(js_to_f64(ctx, argv[1])),
                          static_cast<float>(js_to_f64(ctx, argv[2])),
                          static_cast<float>(js_to_f64(ctx, argv[3])),
                          static_cast<float>(js_to_f64(ctx, argv[4])));
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_fill_rect(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc >= 5) {
            c->fill_rect(static_cast<float>(js_to_f64(ctx, argv[1])),
                         static_cast<float>(js_to_f64(ctx, argv[2])),
                         static_cast<float>(js_to_f64(ctx, argv[3])),
                         static_cast<float>(js_to_f64(ctx, argv[4])));
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_stroke_rect(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc >= 5) {
            c->stroke_rect(static_cast<float>(js_to_f64(ctx, argv[1])),
                           static_cast<float>(js_to_f64(ctx, argv[2])),
                           static_cast<float>(js_to_f64(ctx, argv[3])),
                           static_cast<float>(js_to_f64(ctx, argv[4])));
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_begin_path(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) c->begin_path();
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_close_path(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) c->close_path();
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_move_to(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc >= 3) {
            c->move_to(static_cast<float>(js_to_f64(ctx, argv[1])),
                       static_cast<float>(js_to_f64(ctx, argv[2])));
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_line_to(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc >= 3) {
            c->line_to(static_cast<float>(js_to_f64(ctx, argv[1])),
                       static_cast<float>(js_to_f64(ctx, argv[2])));
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_rect(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc >= 5) {
            c->rect(static_cast<float>(js_to_f64(ctx, argv[1])),
                    static_cast<float>(js_to_f64(ctx, argv[2])),
                    static_cast<float>(js_to_f64(ctx, argv[3])),
                    static_cast<float>(js_to_f64(ctx, argv[4])));
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_arc(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) {
        if (argc >= 6) {
            c->arc(static_cast<float>(js_to_f64(ctx, argv[1])),
                   static_cast<float>(js_to_f64(ctx, argv[2])),
                   static_cast<float>(js_to_f64(ctx, argv[3])),
                   static_cast<float>(js_to_f64(ctx, argv[4])),
                   static_cast<float>(js_to_f64(ctx, argv[5])),
                   argc > 6 && JS_ToBool(ctx, argv[6]) > 0);
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_clip(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) c->clip();
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_fill(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) c->fill();
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_stroke(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv)) c->stroke();
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_draw_image(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* dst = get_canvas_arg(ctx, argc, argv, 0);
    auto* src = get_canvas_arg(ctx, argc, argv, 1);
    if (dst && src && argc >= 10) {
        dst->draw_image(*src,
                        static_cast<float>(js_to_f64(ctx, argv[2])),
                        static_cast<float>(js_to_f64(ctx, argv[3])),
                        static_cast<float>(js_to_f64(ctx, argv[4])),
                        static_cast<float>(js_to_f64(ctx, argv[5])),
                        static_cast<float>(js_to_f64(ctx, argv[6])),
                        static_cast<float>(js_to_f64(ctx, argv[7])),
                        static_cast<float>(js_to_f64(ctx, argv[8])),
                        static_cast<float>(js_to_f64(ctx, argv[9])),
                        argc <= 10 || JS_ToBool(ctx, argv[10]) > 0);
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_measure_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* c = get_canvas_arg(ctx, argc, argv, 0);
    if (!c || argc < 2) return JS_NewFloat64(ctx, 0.0);
    return JS_NewFloat64(ctx, static_cast<double>(c->measure_text_width(js_to_std_string(ctx, argv[1]))));
}
JSValue MvPixiBridge::js_canvas_fill_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv, 0)) {
        if (argc >= 4) {
            c->fill_text(js_to_std_string(ctx, argv[1]),
                         static_cast<float>(js_to_f64(ctx, argv[2])),
                         static_cast<float>(js_to_f64(ctx, argv[3])),
                         argc > 4 ? static_cast<float>(js_to_f64(ctx, argv[4], 0.0)) : 0.0f);
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_stroke_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv, 0)) {
        if (argc >= 4) {
            c->stroke_text(js_to_std_string(ctx, argv[1]),
                           static_cast<float>(js_to_f64(ctx, argv[2])),
                           static_cast<float>(js_to_f64(ctx, argv[3])),
                           argc > 4 ? static_cast<float>(js_to_f64(ctx, argv[4], 0.0)) : 0.0f);
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_get_alpha_pixel(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* c = get_canvas_arg(ctx, argc, argv, 0);
    if (!c || argc < 3) return JS_NewInt32(ctx, 0);
    return JS_NewInt32(ctx, static_cast<int32_t>(c->get_alpha_pixel(js_to_i32(ctx, argv[1]),
                                                                    js_to_i32(ctx, argv[2]))));
}
JSValue MvPixiBridge::js_canvas_get_pixel(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* c = get_canvas_arg(ctx, argc, argv, 0);
    if (!c || argc < 3) return JS_NewString(ctx, "#000000");
    const rhi::Color4 col = c->get_pixel(js_to_i32(ctx, argv[1]), js_to_i32(ctx, argv[2]));
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", col.r, col.g, col.b);
    return JS_NewString(ctx, buf);
}
JSValue MvPixiBridge::js_canvas_get_image_data(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* c = get_canvas_arg(ctx, argc, argv, 0);
    const int x = (argc > 1) ? js_to_i32(ctx, argv[1]) : 0;
    const int y = (argc > 2) ? js_to_i32(ctx, argv[2]) : 0;
    const int w = std::max(1, (argc > 3) ? js_to_i32(ctx, argv[3], 1) : 1);
    const int h = std::max(1, (argc > 4) ? js_to_i32(ctx, argv[4], 1) : 1);
    std::vector<std::uint8_t> rgba;
    if (c) c->get_image_data(x, y, w, h, rgba);
    else rgba.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 0u);

    JSValue ab = JS_NewArrayBufferCopy(ctx, rgba.data(), rgba.size());
    if (JS_IsException(ab)) return ab;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, global, "Uint8ClampedArray");
    JSValue typed = JS_CallConstructor(ctx, ctor, 1, &ab);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, global);
    JS_FreeValue(ctx, ab);
    return typed;
}
JSValue MvPixiBridge::js_canvas_put_image_data(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* c = get_canvas_arg(ctx, argc, argv, 0);
    if (!c || argc < 6) return JS_UNDEFINED;
    const int dx = js_to_i32(ctx, argv[1]);
    const int dy = js_to_i32(ctx, argv[2]);
    const int w = js_to_i32(ctx, argv[3]);
    const int h = js_to_i32(ctx, argv[4]);
    std::size_t byte_off = 0u, byte_len = 0u, bpe = 0u;
    JSValue ab = JS_GetTypedArrayBuffer(ctx, argv[5], &byte_off, &byte_len, &bpe);
    if (!JS_IsException(ab)) {
        std::size_t ab_size = 0u;
        if (const std::uint8_t* ptr = JS_GetArrayBuffer(ctx, &ab_size, ab)) {
            if (byte_off + byte_len <= ab_size) {
                c->put_image_data(dx, dy, w, h, std::span<const std::uint8_t>(ptr + byte_off, byte_len));
            }
        }
        JS_FreeValue(ctx, ab);
    } else {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_adjust_tone(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv, 0)) {
        if (argc >= 4) c->adjust_tone(js_to_i32(ctx, argv[1]), js_to_i32(ctx, argv[2]), js_to_i32(ctx, argv[3]));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_rotate_hue(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv, 0)) {
        if (argc >= 2) c->rotate_hue(js_to_i32(ctx, argv[1]));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_blur(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* c = get_canvas_arg(ctx, argc, argv, 0)) c->blur();
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_canvas_to_data_url(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* c = get_canvas_arg(ctx, argc, argv, 0);
    if (!c) return JS_NewString(ctx, "");
    const std::string mime = (argc > 1) ? js_to_std_string(ctx, argv[1]) : std::string("image/png");
    const double qf = (argc > 2) ? js_to_f64(ctx, argv[2], 0.92) : 0.92;
    const int q = std::clamp(static_cast<int>(qf * 100.0 + 0.5), 1, 100);
    std::string url, uerr;
    if (!c->to_data_url(mime, q, url, uerr)) return JS_NewString(ctx, "");
    return JS_NewStringLen(ctx, url.c_str(), url.size());
}
JSValue MvPixiBridge::js_canvas_mark_dirty(JSContext*, JSValueConst, int, JSValueConst*) {
    return JS_UNDEFINED;
}

JSValue MvPixiBridge::js_vfs_image_exists(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (!self->vfs_ || argc < 1) return JS_FALSE;
    const std::string url = resolve_image_url_alias(js_to_std_string(ctx, argv[0]));
    if (url.empty()) return JS_FALSE;
    return self->vfs_->exists(url) ? JS_TRUE : JS_FALSE;
}

JSValue MvPixiBridge::js_image_prefetch(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (argc > 0 && self->decode_worker_.is_running()) {
        const std::string url = resolve_image_url_alias(js_to_std_string(ctx, argv[0]));
        if (!url.empty()) self->decode_worker_.enqueue_prefetch(url);
    }
    return JS_UNDEFINED;
}

JSValue MvPixiBridge::js_vfs_read_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    JSValue res = JS_NewObject(ctx);
    const std::string url = (argc > 0) ? js_to_std_string(ctx, argv[0]) : std::string{};
    std::string text, rerr;
    if (self->vfs_ && self->vfs_->read_text(url, text, rerr)) {
        JS_SetPropertyStr(ctx, res, "ok", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "text", JS_NewStringLen(ctx, text.c_str(), text.size()));
    } else {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
    }
    return res;
}

JSValue MvPixiBridge::js_vfs_read_binary(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    JSValue res = JS_NewObject(ctx);
    const std::string url = (argc > 0) ? js_to_std_string(ctx, argv[0]) : std::string{};
    std::vector<std::uint8_t> bytes;
    std::string rerr;
    if (self->vfs_ && self->vfs_->read_file(url, bytes, rerr)) {
        JS_SetPropertyStr(ctx, res, "ok", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "buffer", JS_NewArrayBufferCopy(ctx, bytes.data(), bytes.size()));
    } else {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
    }
    return res;
}

JSValue MvPixiBridge::js_eval_script(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    const std::string url = (argc > 0) ? js_to_std_string(ctx, argv[0]) : std::string{};
    std::string serr;
    return self->eval_vfs_script(url, serr) ? JS_TRUE : JS_FALSE;
}

JSValue MvPixiBridge::js_load_font(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (argc >= 2) {
        (void)self->load_font_from_vfs(js_to_std_string(ctx, argv[0]), js_to_std_string(ctx, argv[1]));
    }
    return JS_UNDEFINED;
}

JSValue MvPixiBridge::js_audio_create(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (!self->audio_) return JS_NULL;
    const std::string url = (argc > 0) ? js_to_std_string(ctx, argv[0]) : std::string{};
    const AudioHandle h = self->audio_->create_voice(url);
    return self->wrap_audio_handle(h);
}
JSValue MvPixiBridge::js_audio_destroy(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (argc < 1 || !JS_IsObject(argv[0])) return JS_UNDEFINED;
    auto* box = static_cast<AudioBox*>(JS_GetOpaque(argv[0], self->audio_class_id_));
    if (box && box->handle != 0u) {
        const AudioHandle h = box->handle;
        box->handle = 0u;
        self->unregister_audio_listener(h);
        if (self->audio_) self->audio_->destroy_voice(h);
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_audio_play(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (self->audio_ && argc >= 6) {
        const AudioHandle h = self->audio_handle_from_js(argv[0]);
        if (h != 0u) {
            if (argc > 6 && JS_IsObject(argv[6])) {
                self->register_audio_listener(h, argv[6]);
            }
            self->audio_->play(h,
                               JS_ToBool(ctx, argv[1]) > 0,
                               js_to_f64(ctx, argv[2], 0.0),
                               static_cast<float>(js_to_f64(ctx, argv[3], 1.0)),
                               static_cast<float>(js_to_f64(ctx, argv[4], 1.0)),
                               static_cast<float>(js_to_f64(ctx, argv[5], 0.0)));
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_audio_stop(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (argc > 0) {
        const AudioHandle h = self->audio_handle_from_js(argv[0]);
        if (h != 0u) {
            self->unregister_audio_listener(h);
            if (self->audio_) self->audio_->stop(h);
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_audio_set_params(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (self->audio_ && argc >= 4) {
        const AudioHandle h = self->audio_handle_from_js(argv[0]);
        if (h != 0u) {
            self->audio_->set_params(h,
                                     static_cast<float>(js_to_f64(ctx, argv[1], 1.0)),
                                     static_cast<float>(js_to_f64(ctx, argv[2], 1.0)),
                                     static_cast<float>(js_to_f64(ctx, argv[3], 0.0)));
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_audio_fade_in(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (self->audio_ && argc >= 2) {
        const AudioHandle h = self->audio_handle_from_js(argv[0]);
        if (h != 0u) self->audio_->fade_in(h, static_cast<float>(js_to_f64(ctx, argv[1], 0.0)));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_audio_fade_out(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (self->audio_ && argc >= 2) {
        const AudioHandle h = self->audio_handle_from_js(argv[0]);
        const float dur = static_cast<float>(js_to_f64(ctx, argv[1], 0.0));
        if (h != 0u) {
            if (dur <= 0.0f) self->unregister_audio_listener(h);
            self->audio_->fade_out(h, dur);
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_audio_set_master_vol(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (self->audio_ && argc > 0) {
        self->audio_->set_master_volume(static_cast<float>(js_to_f64(ctx, argv[0], 1.0)));
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_audio_is_ready(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (!self->audio_ || argc < 1) return JS_TRUE;
    const AudioHandle h = self->audio_handle_from_js(argv[0]);
    return (h == 0u || self->audio_->is_ready(h)) ? JS_TRUE : JS_FALSE;
}
JSValue MvPixiBridge::js_audio_is_playing(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (!self->audio_ || argc < 1) return JS_FALSE;
    const AudioHandle h = self->audio_handle_from_js(argv[0]);
    return (h != 0u && self->audio_->is_playing(h)) ? JS_TRUE : JS_FALSE;
}
JSValue MvPixiBridge::js_audio_seek(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (!self->audio_ || argc < 1) return JS_NewFloat64(ctx, 0.0);
    const AudioHandle h = self->audio_handle_from_js(argv[0]);
    return JS_NewFloat64(ctx, (h != 0u) ? self->audio_->seek_seconds(h) : 0.0);
}

JSValue MvPixiBridge::js_storage_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (!self->save_ || argc < 1) return JS_NULL;
    std::string val;
    if (!self->save_->load_item(js_to_std_string(ctx, argv[0]), val)) return JS_NULL;
    return JS_NewStringLen(ctx, val.c_str(), val.size());
}
JSValue MvPixiBridge::js_storage_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (self->save_ && argc >= 2) {
        std::string serr;
        if (!self->save_->save_item(js_to_std_string(ctx, argv[0]), js_to_std_string(ctx, argv[1]), serr)) {
            winter::log_error("MvPixiBridge", "storageSet failed: %s", serr.c_str());
            return JS_ThrowPlainError(ctx, "%s",
                                      serr.empty() ? "storageSet failed" : serr.c_str());
        }
    }
    return JS_UNDEFINED;
}
JSValue MvPixiBridge::js_storage_remove(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (self->save_ && argc >= 1) (void)self->save_->remove_item(js_to_std_string(ctx, argv[0]));
    return JS_UNDEFINED;
}

JSValue MvPixiBridge::js_input_form_prompt(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    const std::string arg_str = (argc > 0) ? js_to_std_string(ctx, argv[0]) : std::string{};
    const std::string cur_name = (argc > 1) ? js_to_std_string(ctx, argv[1]) : std::string{};
    const ParsedInputFormArgs parsed = MvInputFormBridge::parse_args(arg_str);
    MvInputFormRequest req{};
    req.actor_id = parsed.actor_id;
    req.max_chars = parsed.max_chars;
    // Winter Memories Actor 1 default name: "弟弟"
    req.initial_text = cur_name.empty() ? std::string("\xE5\xBC\x9F\xE5\xBC\x9F") : cur_name;
    req.header_text = "\xE8\xAF\xB7\xE8\xBE\x93\xE5\x85\xA5\xE4\xB8\xBB\xE4\xBA\xBA\xE5\x85\xAC\xE7\x9A\x84\xE5\x90\x8D\xE5\xAD\x97";
    const MvInputFormResult out = MvInputFormBridge::execute(self->input_form_, req);

    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "actorId", JS_NewInt32(ctx, req.actor_id));
    JS_SetPropertyStr(ctx, obj, "submitted", out.submitted ? JS_TRUE : JS_FALSE);
    JS_SetPropertyStr(ctx, obj, "text", JS_NewStringLen(ctx, out.text.c_str(), out.text.size()));
    return obj;
}

JSValue MvPixiBridge::js_snap_stage(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (argc < 2) return JS_FALSE;
    auto* dst = get_canvas_arg(ctx, argc, argv, 1);
    if (!dst) return JS_FALSE;
    const int w = (argc > 2) ? js_to_i32(ctx, argv[2], kMvLogicalW) : kMvLogicalW;
    const int h = (argc > 3) ? js_to_i32(ctx, argv[3], kMvLogicalH) : kMvLogicalH;
    // Wave 11 B12: run heavy software stage extraction + rasterization at 1785 MHz ('S'),
    // re-entrant with outer SceneManager.snapForBackground / DataManager.saveGameWithoutRescue.
    struct SnapBoostGuard {
        MvPixiBridge* bridge = nullptr;
        explicit SnapBoostGuard(MvPixiBridge* b) noexcept : bridge(b) {
            if (bridge && bridge->boost_scope_cb_) {
                bridge->boost_scope_cb_(true, 'S');
            }
        }
        ~SnapBoostGuard() {
            if (bridge && bridge->boost_scope_cb_) {
                bridge->boost_scope_cb_(false, 'S');
            }
        }
        SnapBoostGuard(const SnapBoostGuard&) = delete;
        SnapBoostGuard& operator=(const SnapBoostGuard&) = delete;
    } boost_guard(self);
    MvRenderFrame frame;
    if (!MvSceneExtractor::extract(*self, argv[0], w, h, frame)) return JS_FALSE;
    vfs::RgbaImage img;
    std::string rerr;
    if (!MvSoftwareRenderer::render(frame, img, rerr)) {
        winter::log_warn("MvPixiBridge", "snapStage render failed: %s", rerr.c_str());
        return JS_FALSE;
    }
    dst->assign_image(std::move(img));
    return JS_TRUE;
}

JSValue MvPixiBridge::js_record_stage(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc > 0) from_ctx(ctx)->set_last_rendered_stage(argv[0]);
    return JS_UNDEFINED;
}

JSValue MvPixiBridge::js_now_ms(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    return JS_NewFloat64(ctx, from_ctx(ctx)->now_ms_);
}

JSValue MvPixiBridge::js_epoch_ms(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    auto* self = from_ctx(ctx);
    return JS_NewFloat64(ctx, static_cast<double>(self->base_epoch_ms_) + self->now_ms_);
}

JSValue MvPixiBridge::js_set_timeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_NewUint32(ctx, 0u);
    const double delay = std::max(0.0, argc > 1 ? js_to_f64(ctx, argv[1], 0.0) : 0.0);
    const std::uint32_t id = self->next_timer_id_++;
    self->timers_.push_back(TimerEntry{id, self->now_ms_ + delay, 0.0, false, JS_DupValue(ctx, argv[0])});
    return JS_NewUint32(ctx, id);
}

JSValue MvPixiBridge::js_set_interval(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_NewUint32(ctx, 0u);
    const double iv = std::max(1.0, argc > 1 ? js_to_f64(ctx, argv[1], 16.0) : 16.0);
    const std::uint32_t id = self->next_timer_id_++;
    self->timers_.push_back(TimerEntry{id, self->now_ms_ + iv, iv, false, JS_DupValue(ctx, argv[0])});
    return JS_NewUint32(ctx, id);
}

JSValue MvPixiBridge::js_clear_timer(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    const std::uint32_t id = static_cast<std::uint32_t>(js_to_i32(ctx, argc > 0 ? argv[0] : JS_UNDEFINED, 0));
    for (auto& t : self->timers_) {
        if (t.id == id) t.cancelled = true;
    }
    return JS_UNDEFINED;
}

JSValue MvPixiBridge::js_raf(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_NewUint32(ctx, 0u);
    const std::uint32_t id = self->next_timer_id_++;
    self->rafs_.push_back(RafEntry{id, false, JS_DupValue(ctx, argv[0])});
    return JS_NewUint32(ctx, id);
}

JSValue MvPixiBridge::js_cancel_raf(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    const std::uint32_t id = static_cast<std::uint32_t>(js_to_i32(ctx, argc > 0 ? argv[0] : JS_UNDEFINED, 0));
    for (auto& r : self->rafs_) {
        if (r.id == id) r.cancelled = true;
    }
    return JS_UNDEFINED;
}

JSValue MvPixiBridge::js_log(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    const int lvl = (argc > 0) ? js_to_i32(ctx, argv[0], 1) : 1;
    const std::string msg = (argc > 1) ? js_to_std_string(ctx, argv[1]) : std::string{};
    switch (lvl) {
    case 0: winter::log_debug("MVJS", "%s", msg.c_str()); break;
    case 2: winter::log_warn("MVJS", "%s", msg.c_str()); break;
    case 3: winter::log_error("MVJS", "%s", msg.c_str()); break;
    default: winter::log_info("MVJS", "%s", msg.c_str()); break;
    }
    return JS_UNDEFINED;
}

JSValue MvPixiBridge::js_transform_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (argc < 1) return JS_NewString(ctx, "");
    if (!self->text_transform_) return JS_DupValue(ctx, argv[0]);
    const std::string in = js_to_std_string(ctx, argv[0]);
    const std::string out = self->text_transform_(in);
    return JS_NewStringLen(ctx, out.c_str(), out.size());
}

JSValue MvPixiBridge::js_set_pcc_invalid_switch(JSContext* ctx, JSValueConst, int argc,
                                                JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (argc >= 1) {
        self->pcc_invalid_switch_id_ = std::max(0, js_to_i32(ctx, argv[0], 7));
    }
    return JS_UNDEFINED;
}

JSValue MvPixiBridge::js_tune_gc(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (!self || !self->rt_) return JS_UNDEFINED;
    const bool allow_collect = (argc >= 1) && (JS_ToBool(ctx, argv[0]) > 0);
    const std::size_t high_watermark =
        self->full_ram_mode_ ? (550u * 1024u * 1024u) : (192u * 1024u * 1024u);
    const std::size_t headroom =
        self->full_ram_mode_ ? (128u * 1024u * 1024u) : (24u * 1024u * 1024u);
    // O(1) tracked QuickJS malloc_size via JSMallocFunctions (ZERO JS_ComputeMemoryUsage walks!).
    std::size_t live = self->js_malloc_tracker_.live_bytes;
    if (allow_collect && live > high_watermark) {
        JS_RunGC(self->rt_);
        live = self->js_malloc_tracker_.live_bytes;
    }
    if (self->last_gc_live_bytes_ == 0u || allow_collect || live > self->last_gc_live_bytes_) {
        self->last_gc_live_bytes_ = live;
    }
    JS_SetGCThreshold(self->rt_, live + headroom);
    return JS_UNDEFINED;
}

void MvPixiBridge::qjs_gc_hook(JSRuntime*, int is_end, void* opaque) {
    auto* self = static_cast<MvPixiBridge*>(opaque);
    if (!self) return;
    if (!is_end) {
        if (self->boost_scope_cb_) {
            self->boost_scope_cb_(true, 'G');
        }
        self->gc_start_us_ = now_monotonic_us();
        self->gc_in_progress_ = true;
    } else {
        if (self->gc_in_progress_) {
            const std::uint64_t end_us = now_monotonic_us();
            const std::uint64_t dur_us =
                (end_us >= self->gc_start_us_) ? (end_us - self->gc_start_us_) : 0u;
            self->gc_in_progress_ = false;
            ++self->last_step_perf_.gc_count;
            self->last_step_perf_.gc_us += dur_us;
            if (dur_us > self->last_step_perf_.gc_max_us) {
                self->last_step_perf_.gc_max_us = dur_us;
            }
        }
        if (self->boost_scope_cb_) {
            self->boost_scope_cb_(false, 'G');
        }
    }
}

JSValue MvPixiBridge::js_boost_scope(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = from_ctx(ctx);
    if (!self || !self->boost_scope_cb_ || argc < 1) return JS_UNDEFINED;
    const bool enabled = (JS_ToBool(ctx, argv[0]) > 0);
    char reason = 'S';
    if (argc >= 2 && JS_IsString(argv[1])) {
        const char* s = JS_ToCString(ctx, argv[1]);
        if (s && s[0] != '\0') reason = s[0];
        if (s) JS_FreeCString(ctx, s);
    }
    self->boost_scope_cb_(enabled, reason);
    return JS_UNDEFINED;
}

std::string MvPixiBridge::lz_compress_to_base64(std::string_view utf8) {
    // 1. Convert UTF-8 input into exact JS UTF-16 code units (matches String.prototype.charCodeAt).
    std::vector<std::uint16_t> u16;
    u16.reserve(utf8.size());
    for (std::size_t i = 0u; i < utf8.size();) {
        const auto b0 = static_cast<unsigned char>(utf8[i++]);
        std::uint32_t cp = 0xFFFDu;
        if (b0 < 0x80u) {
            cp = b0;
        } else if ((b0 & 0xE0u) == 0xC0u && i < utf8.size()) {
            const auto b1 = static_cast<unsigned char>(utf8[i]);
            if ((b1 & 0xC0u) == 0x80u) {
                ++i;
                cp = (static_cast<std::uint32_t>(b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            }
        } else if ((b0 & 0xF0u) == 0xE0u && i + 1u < utf8.size()) {
            const auto b1 = static_cast<unsigned char>(utf8[i]);
            const auto b2 = static_cast<unsigned char>(utf8[i + 1u]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                i += 2u;
                cp = (static_cast<std::uint32_t>(b0 & 0x0Fu) << 12) |
                     (static_cast<std::uint32_t>(b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            }
        } else if ((b0 & 0xF8u) == 0xF0u && i + 2u < utf8.size()) {
            const auto b1 = static_cast<unsigned char>(utf8[i]);
            const auto b2 = static_cast<unsigned char>(utf8[i + 1u]);
            const auto b3 = static_cast<unsigned char>(utf8[i + 2u]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
                i += 3u;
                cp = (static_cast<std::uint32_t>(b0 & 0x07u) << 18) |
                     (static_cast<std::uint32_t>(b1 & 0x3Fu) << 12) |
                     (static_cast<std::uint32_t>(b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
            }
        }
        if (cp <= 0xFFFFu) {
            u16.push_back(static_cast<std::uint16_t>(cp));
        } else if (cp <= 0x10FFFFu) {
            const std::uint32_t sub = cp - 0x10000u;
            u16.push_back(static_cast<std::uint16_t>(0xD800u + (sub >> 10)));
            u16.push_back(static_cast<std::uint16_t>(0xDC00u + (sub & 0x3FFu)));
        } else {
            u16.push_back(0xFFFDu);
        }
    }

    // 2. Bit-exact LZString.compress() over UTF-16 code units using flat open-addressing LZW trie.
    static constexpr std::uint64_t kEmptyKey = ~std::uint64_t{0u};
    std::vector<std::uint32_t> ascii_code(256u, 0u);
    std::vector<std::uint8_t> ascii_to_create(256u, 0u);
    std::unordered_map<std::uint16_t, std::uint32_t> wide_code;
    std::unordered_map<std::uint16_t, std::uint8_t> wide_to_create;

    std::size_t ht_mask = 4095u;
    std::size_t ht_count = 0u;
    std::vector<std::uint64_t> ht_keys(ht_mask + 1u, kEmptyKey);
    std::vector<std::uint32_t> ht_vals(ht_mask + 1u, 0u);

    auto hash_key = [](std::uint64_t k) noexcept -> std::size_t {
        k ^= k >> 33;
        k *= 0xff51afd7ed558ccdULL;
        k ^= k >> 33;
        return static_cast<std::size_t>(k);
    };
    auto ht_grow = [&]() {
        const std::size_t new_cap = (ht_mask + 1u) * 2u;
        const std::size_t new_mask = new_cap - 1u;
        std::vector<std::uint64_t> nk(new_cap, kEmptyKey);
        std::vector<std::uint32_t> nv(new_cap, 0u);
        for (std::size_t i = 0u; i <= ht_mask; ++i) {
            const std::uint64_t k = ht_keys[i];
            if (k == kEmptyKey) continue;
            std::size_t slot = hash_key(k) & new_mask;
            while (nk[slot] != kEmptyKey) slot = (slot + 1u) & new_mask;
            nk[slot] = k;
            nv[slot] = ht_vals[i];
        }
        ht_keys.swap(nk);
        ht_vals.swap(nv);
        ht_mask = new_mask;
    };
    auto ht_find = [&](std::uint64_t k, std::uint32_t& out_v) noexcept -> bool {
        std::size_t slot = hash_key(k) & ht_mask;
        while (true) {
            const std::uint64_t cur = ht_keys[slot];
            if (cur == k) {
                out_v = ht_vals[slot];
                return true;
            }
            if (cur == kEmptyKey) return false;
            slot = (slot + 1u) & ht_mask;
        }
    };
    auto ht_insert = [&](std::uint64_t k, std::uint32_t v) {
        if ((ht_count + 1u) * 10u >= (ht_mask + 1u) * 6u) ht_grow();
        std::size_t slot = hash_key(k) & ht_mask;
        while (ht_keys[slot] != kEmptyKey) slot = (slot + 1u) & ht_mask;
        ht_keys[slot] = k;
        ht_vals[slot] = v;
        ++ht_count;
    };

    std::uint32_t enlarge_in = 2u;
    std::uint32_t dict_size = 3u;
    int num_bits = 2;
    std::uint16_t data_val = 0u;
    int data_pos = 0;
    std::vector<std::uint16_t> out_words;
    out_words.reserve(u16.size() / 4u + 16u);

    auto emit_bits_lsb = [&](std::uint32_t val, int nbits) {
        for (int t = 0; t < nbits; ++t) {
            data_val = static_cast<std::uint16_t>((data_val << 1) | (val & 1u));
            if (data_pos == 15) {
                data_pos = 0;
                out_words.push_back(data_val);
                data_val = 0u;
            } else {
                ++data_pos;
            }
            val >>= 1;
        }
    };
    auto check_enlarge = [&]() noexcept {
        if (--enlarge_in == 0u) {
            enlarge_in = 1u << num_bits;
            ++num_bits;
        }
    };
    auto emit_w = [&](std::uint32_t w_code, bool w_is_single, std::uint16_t w_ch) {
        bool to_create = false;
        if (w_is_single) {
            if (w_ch < 256u) {
                if (ascii_to_create[w_ch]) {
                    to_create = true;
                    ascii_to_create[w_ch] = 0u;
                }
            } else {
                auto it = wide_to_create.find(w_ch);
                if (it != wide_to_create.end()) {
                    to_create = true;
                    wide_to_create.erase(it);
                }
            }
        }
        if (to_create) {
            if (w_ch < 256u) {
                emit_bits_lsb(0u, num_bits);
                emit_bits_lsb(w_ch, 8);
            } else {
                emit_bits_lsb(1u, num_bits);
                emit_bits_lsb(w_ch, 16);
            }
            check_enlarge();
        } else {
            emit_bits_lsb(w_code, num_bits);
        }
        check_enlarge();
    };

    bool w_empty = true;
    std::uint32_t w_code = 0u;
    bool w_is_single = false;
    std::uint16_t w_single_ch = 0u;

    for (std::uint16_t ch : u16) {
        std::uint32_t c_code = 0u;
        if (ch < 256u) {
            c_code = ascii_code[ch];
            if (c_code == 0u) {
                c_code = dict_size++;
                ascii_code[ch] = c_code;
                ascii_to_create[ch] = 1u;
            }
        } else {
            auto it = wide_code.find(ch);
            if (it == wide_code.end()) {
                c_code = dict_size++;
                wide_code.emplace(ch, c_code);
                wide_to_create.emplace(ch, 1u);
            } else {
                c_code = it->second;
            }
        }

        if (w_empty) {
            w_empty = false;
            w_code = c_code;
            w_is_single = true;
            w_single_ch = ch;
            continue;
        }
        const std::uint64_t pkey = (static_cast<std::uint64_t>(w_code) << 16) | ch;
        std::uint32_t next_code = 0u;
        if (ht_find(pkey, next_code)) {
            w_code = next_code;
            w_is_single = false;
        } else {
            emit_w(w_code, w_is_single, w_single_ch);
            ht_insert(pkey, dict_size++);
            w_code = c_code;
            w_is_single = true;
            w_single_ch = ch;
        }
    }
    if (!w_empty) {
        emit_w(w_code, w_is_single, w_single_ch);
    }
    // Emit EOF marker (2) and pad final 16-bit word
    emit_bits_lsb(2u, num_bits);
    while (true) {
        data_val = static_cast<std::uint16_t>(data_val << 1);
        if (data_pos == 15) {
            out_words.push_back(data_val);
            break;
        }
        ++data_pos;
    }

    // 3. Standard Base64 encode of big-endian UTF-16 word bytes (exact LZString.compressToBase64).
    static constexpr char kKeyStr[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=";
    const std::size_t nbytes = out_words.size() * 2u;
    std::string b64;
    b64.reserve(((nbytes + 2u) / 3u) * 4u);
    auto byte_at = [&](std::size_t bi) noexcept -> std::uint8_t {
        const std::uint16_t w = out_words[bi >> 1];
        return static_cast<std::uint8_t>((bi & 1u) ? (w & 0xFFu) : (w >> 8));
    };
    for (std::size_t f = 0u; f < nbytes; f += 3u) {
        const std::uint32_t b0 = byte_at(f);
        const bool has1 = (f + 1u < nbytes);
        const bool has2 = (f + 2u < nbytes);
        const std::uint32_t b1 = has1 ? byte_at(f + 1u) : 0u;
        const std::uint32_t b2 = has2 ? byte_at(f + 2u) : 0u;
        const std::uint32_t s = b0 >> 2;
        const std::uint32_t o = ((b0 & 3u) << 4) | (b1 >> 4);
        const std::uint32_t u = has1 ? (((b1 & 15u) << 2) | (b2 >> 6)) : 64u;
        const std::uint32_t a = has2 ? (b2 & 63u) : 64u;
        b64.push_back(kKeyStr[s]);
        b64.push_back(kKeyStr[o]);
        b64.push_back(kKeyStr[u]);
        b64.push_back(kKeyStr[a]);
    }
    return b64;
}

bool MvPixiBridge::lz_decompress_from_base64(std::string_view b64, std::string& out_utf8) {
    out_utf8.clear();
    if (b64.empty()) return false;

    static constexpr std::array<std::int8_t, 256> kB64Lut = []() constexpr {
        std::array<std::int8_t, 256> t{};
        t.fill(-1);
        for (int i = 0; i < 26; ++i) t[static_cast<std::size_t>('A' + i)] = static_cast<std::int8_t>(i);
        for (int i = 0; i < 26; ++i) t[static_cast<std::size_t>('a' + i)] = static_cast<std::int8_t>(26 + i);
        for (int i = 0; i < 10; ++i) t[static_cast<std::size_t>('0' + i)] = static_cast<std::int8_t>(52 + i);
        t[static_cast<std::size_t>('+')] = 62;
        t[static_cast<std::size_t>('/')] = 63;
        t[static_cast<std::size_t>('=')] = 64;
        return t;
    }();

    // 1. Decode valid Base64 chars into big-endian UTF-16 words (matching LZString.decompressFromBase64).
    std::vector<std::uint16_t> words;
    words.reserve((b64.size() * 3u) / 8u + 4u);
    std::size_t p = 0u;
    const std::size_t blen = b64.size();
    auto next_b64 = [&]() noexcept -> std::int8_t {
        while (p < blen) {
            const std::int8_t v = kB64Lut[static_cast<unsigned char>(b64[p++])];
            if (v >= 0) return v;
        }
        return -1;
    };
    std::uint32_t n = 0u;
    std::uint16_t carry = 0u;
    while (true) {
        const std::int8_t u = next_b64();
        if (u < 0) break;
        const std::int8_t a = next_b64();
        const std::int8_t f = next_b64();
        const std::int8_t l = next_b64();
        if (a < 0 || f < 0 || l < 0) break;
        const std::uint32_t i_b = ((static_cast<std::uint32_t>(u) << 2) | (static_cast<std::uint32_t>(a) >> 4)) & 0xFFu;
        const std::uint32_t s_b = (((static_cast<std::uint32_t>(a) & 15u) << 4) | (static_cast<std::uint32_t>(f) >> 2)) & 0xFFu;
        const std::uint32_t o_b = (((static_cast<std::uint32_t>(f) & 3u) << 6) | static_cast<std::uint32_t>(l)) & 0xFFu;
        if ((n & 1u) == 0u) {
            carry = static_cast<std::uint16_t>(i_b << 8);
            if (f != 64) words.push_back(static_cast<std::uint16_t>(carry | s_b));
            if (l != 64) carry = static_cast<std::uint16_t>(o_b << 8);
        } else {
            words.push_back(static_cast<std::uint16_t>(carry | i_b));
            if (f != 64) carry = static_cast<std::uint16_t>(s_b << 8);
            if (l != 64) words.push_back(static_cast<std::uint16_t>(carry | o_b));
        }
        n += 3u;
    }
    if (words.empty()) return false;

    // 2. Bit-exact LZString.decompress() using O(1)-per-entry parent-link LZW tree.
    struct LzwNode {
        std::int32_t parent = -1;
        std::uint16_t ch = 0u;
        std::uint16_t first_ch = 0u;
        std::uint32_t len = 0u;
    };
    std::vector<LzwNode> dict(4u);
    std::uint32_t enlarge_in = 4u;
    std::uint32_t dict_size = 4u;
    int num_bits = 3;

    std::size_t widx = 1u;
    std::uint32_t cur_val = words[0];
    std::uint32_t bit_pos = 32768u;
    auto read_bits = [&](int nbits) noexcept -> std::uint32_t {
        std::uint32_t bits = 0u;
        const std::uint32_t maxp = 1u << nbits;
        std::uint32_t power = 1u;
        while (power != maxp) {
            const std::uint32_t resb = cur_val & bit_pos;
            bit_pos >>= 1;
            if (bit_pos == 0u) {
                bit_pos = 32768u;
                cur_val = (widx < words.size()) ? words[widx] : 0u;
                ++widx;
            }
            if (resb > 0u) bits |= power;
            power <<= 1;
        }
        return bits;
    };

    const std::uint32_t first_kind = read_bits(2);
    std::uint16_t first_ch = 0u;
    if (first_kind == 0u) {
        first_ch = static_cast<std::uint16_t>(read_bits(8));
    } else if (first_kind == 1u) {
        first_ch = static_cast<std::uint16_t>(read_bits(16));
    } else if (first_kind == 2u) {
        return true; // Valid empty string
    } else {
        return false;
    }

    dict[3] = LzwNode{-1, first_ch, first_ch, 1u};
    std::int32_t prev_idx = 3;
    std::vector<std::uint16_t> out_u16;
    out_u16.reserve(words.size() * 4u);
    out_u16.push_back(first_ch);

    auto append_node = [&](std::int32_t node_idx) {
        const std::uint32_t len = dict[static_cast<std::size_t>(node_idx)].len;
        const std::size_t old_sz = out_u16.size();
        out_u16.resize(old_sz + len);
        std::size_t dst = old_sz + len;
        std::int32_t cur = node_idx;
        while (cur >= 0 && dst > old_sz) {
            const LzwNode& nd = dict[static_cast<std::size_t>(cur)];
            out_u16[--dst] = nd.ch;
            cur = nd.parent;
        }
    };

    while (true) {
        if (widx > words.size()) {
            out_utf8.clear();
            return true;
        }
        std::uint32_t c = read_bits(num_bits);
        if (c == 0u) {
            const std::uint16_t ch = static_cast<std::uint16_t>(read_bits(8));
            dict.push_back(LzwNode{-1, ch, ch, 1u});
            c = dict_size++;
            --enlarge_in;
        } else if (c == 1u) {
            const std::uint16_t ch = static_cast<std::uint16_t>(read_bits(16));
            dict.push_back(LzwNode{-1, ch, ch, 1u});
            c = dict_size++;
            --enlarge_in;
        } else if (c == 2u) {
            break;
        }

        if (enlarge_in == 0u) {
            enlarge_in = 1u << num_bits;
            ++num_bits;
        }

        std::int32_t entry_idx = -1;
        if (c < dict.size() && dict[c].len > 0u) {
            entry_idx = static_cast<std::int32_t>(c);
        } else if (c == dict_size) {
            // KwKwK case: entry = prev + prev[0]
            const LzwNode pnd = dict[static_cast<std::size_t>(prev_idx)];
            dict.push_back(LzwNode{prev_idx, pnd.first_ch, pnd.first_ch, pnd.len + 1u});
            entry_idx = static_cast<std::int32_t>(dict_size++);
            append_node(entry_idx);
            --enlarge_in;
            prev_idx = entry_idx;
            if (enlarge_in == 0u) {
                enlarge_in = 1u << num_bits;
                ++num_bits;
            }
            continue;
        } else {
            return false;
        }

        append_node(entry_idx);
        const LzwNode pnd = dict[static_cast<std::size_t>(prev_idx)];
        const std::uint16_t e_first = dict[static_cast<std::size_t>(entry_idx)].first_ch;
        dict.push_back(LzwNode{prev_idx, e_first, pnd.first_ch, pnd.len + 1u});
        ++dict_size;
        --enlarge_in;
        prev_idx = entry_idx;
        if (enlarge_in == 0u) {
            enlarge_in = 1u << num_bits;
            ++num_bits;
        }
    }

    // 3. Convert UTF-16 output back to UTF-8 (handling surrogate pairs cleanly).
    out_utf8.reserve(out_u16.size());
    auto emit_utf8 = [&](std::uint32_t cp) {
        if (cp < 0x80u) {
            out_utf8.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out_utf8.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out_utf8.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out_utf8.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out_utf8.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out_utf8.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out_utf8.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out_utf8.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out_utf8.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out_utf8.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    };
    for (std::size_t i = 0u; i < out_u16.size(); ++i) {
        const std::uint32_t w1 = out_u16[i];
        if (w1 >= 0xD800u && w1 <= 0xDBFFu && i + 1u < out_u16.size()) {
            const std::uint32_t w2 = out_u16[i + 1u];
            if (w2 >= 0xDC00u && w2 <= 0xDFFFu) {
                ++i;
                emit_utf8(0x10000u + (((w1 - 0xD800u) << 10) | (w2 - 0xDC00u)));
                continue;
            }
        }
        emit_utf8(w1);
    }
    return true;
}

JSValue MvPixiBridge::js_lz_compress_to_base64(JSContext* ctx, JSValueConst, int argc,
                                               JSValueConst* argv) {
    if (argc < 1 || JS_IsNull(argv[0]) || JS_IsUndefined(argv[0])) {
        return JS_NewString(ctx, "");
    }
    std::size_t len = 0u;
    const char* s = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!s) return JS_EXCEPTION;
    const std::string out = lz_compress_to_base64(std::string_view(s, len));
    JS_FreeCString(ctx, s);
    return JS_NewStringLen(ctx, out.c_str(), out.size());
}

JSValue MvPixiBridge::js_lz_decompress_from_base64(JSContext* ctx, JSValueConst, int argc,
                                                   JSValueConst* argv) {
    if (argc < 1 || JS_IsNull(argv[0]) || JS_IsUndefined(argv[0])) {
        return JS_NewString(ctx, "");
    }
    std::size_t len = 0u;
    const char* s = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!s) return JS_EXCEPTION;
    if (len == 0u) {
        JS_FreeCString(ctx, s);
        return JS_NULL;
    }
    std::string out;
    const bool ok = lz_decompress_from_base64(std::string_view(s, len), out);
    JS_FreeCString(ctx, s);
    if (!ok) return JS_NULL;
    return JS_NewStringLen(ctx, out.c_str(), out.size());
}

JSValue MvPixiBridge::js_fast_step_list(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 8) return JS_NewInt32(ctx, 0);
    std::size_t byte_off = 0u;
    std::size_t byte_len = 0u;
    std::size_t bpe = 0u;
    JSValue ab = JS_GetTypedArrayBuffer(ctx, argv[0], &byte_off, &byte_len, &bpe);
    if (JS_IsException(ab)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return JS_DupValue(ctx, argv[1]);
    }
    std::size_t ab_size = 0u;
    std::uint8_t* ab_ptr = JS_GetArrayBuffer(ctx, &ab_size, ab);
    std::int32_t idx = 0;
    std::int32_t len = 0;
    std::int32_t sw_lim = 0;
    std::int32_t var_lim = 0;
    (void)JS_ToInt32(ctx, &idx, argv[1]);
    (void)JS_ToInt32(ctx, &len, argv[2]);
    (void)JS_ToInt32(ctx, &sw_lim, argv[6]);
    (void)JS_ToInt32(ctx, &var_lim, argv[7]);
    if (!ab_ptr || bpe != 4u || idx < 0 || len <= 0 ||
        byte_off + static_cast<std::size_t>(len) * 8u * 4u > ab_size) {
        JS_FreeValue(ctx, ab);
        return JS_NewInt32(ctx, idx);
    }

    auto* self = from_ctx(ctx);
    const auto* ops = reinterpret_cast<const std::int32_t*>(ab_ptr + byte_off);
    JSValueConst sw_data = argv[3];
    JSValueConst var_data = argv[4];
    JSValueConst branch_arr = argv[5];
    JSValueConst pics_arr = (argc >= 9) ? argv[8] : JS_UNDEFINED;
    const bool has_pics = JS_IsArray(pics_arr);

    // Reads numeric variable matching vanilla `$gameVariables.value(vid)` (`this._data[vid] || 0`),
    // coalescing `undefined`/`null`/`NaN` -> `0.0` and yielding to JS on strings/booleans/objects.
    auto read_var_value_num = [&](std::int32_t vid, double& out_val) noexcept -> bool {
        if (vid < 0) {
            out_val = 0.0;
            return true;
        }
        JSValue v = JS_GetPropertyUint32(ctx, var_data, static_cast<std::uint32_t>(vid));
        if (JS_IsUndefined(v) || JS_IsNull(v)) {
            out_val = 0.0;
            return true;
        }
        if (JS_IsNumber(v)) {
            const bool ok = (JS_ToFloat64(ctx, &out_val, v) == 0);
            JS_FreeValue(ctx, v);
            if (!ok) return false;
            if (std::isnan(out_val)) out_val = 0.0;
            return true;
        }
        JS_FreeValue(ctx, v);
        return false; // String/bool/object variable -> stop cleanly and let JS handle
    };

    // Exact no-op match for `Game_Variables.prototype.setValue(vid, target)`:
    // rejects `null`, `NaN`, and non-numbers so `setValue` overwrites them cleanly.
    auto dest_var_equals_num = [&](std::int32_t vid, double target) noexcept -> bool {
        JSValue v = JS_GetPropertyUint32(ctx, var_data, static_cast<std::uint32_t>(vid));
        if (JS_IsUndefined(v)) {
            return target == 0.0;
        }
        if (JS_IsNumber(v)) {
            double cur = 0.0;
            const bool ok = (JS_ToFloat64(ctx, &cur, v) == 0);
            JS_FreeValue(ctx, v);
            return ok && !std::isnan(cur) && (cur == target);
        }
        JS_FreeValue(ctx, v);
        return false;
    };

    int steps = 0;
    constexpr int kMaxSteps = 10000;
    std::int32_t seen_413_pc[8]{};
    int seen_413_n = 0;
    while (idx >= 0 && idx < len && steps < kMaxSteps) {
        const std::int32_t* ins = ops + static_cast<std::size_t>(idx) * 8u;
        const std::int32_t op = ins[0];
        ++steps;
        if (op == 0) {
            idx = ins[2];
            continue;
        }
        if (op == 2) {
            // code 111 p0==0 (Switch)
            const std::int32_t sw_id = ins[2];
            bool bval = false;
            if (sw_id >= 0) {
                JSValue sv = JS_GetPropertyUint32(ctx, sw_data, static_cast<std::uint32_t>(sw_id));
                bval = (JS_ToBool(ctx, sv) > 0);
                JS_FreeValue(ctx, sv);
            }
            const bool res = (bval == (ins[3] != 0));
            if (ins[6] != 0) {
                JS_SetPropertyUint32(ctx, branch_arr, static_cast<std::uint32_t>(ins[1]),
                                     JS_NewBool(ctx, res ? 1 : 0));
            }
            idx = res ? (idx + 1) : ins[5];
            continue;
        }
        if (op == 3 || op == 4) {
            // code 111 p0==1 (Var vs Const / Var vs Var)
            double v1 = 0.0;
            double v2 = 0.0;
            if (!read_var_value_num(ins[2], v1)) break;
            if (op == 3) {
                v2 = static_cast<double>(ins[3]);
            } else {
                if (!read_var_value_num(ins[3], v2)) break;
            }
            bool res = false;
            switch (ins[4]) {
                case 0: res = (v1 == v2); break;
                case 1: res = (v1 >= v2); break;
                case 2: res = (v1 <= v2); break;
                case 3: res = (v1 > v2); break;
                case 4: res = (v1 < v2); break;
                default: res = (v1 != v2); break;
            }
            if (ins[6] != 0) {
                JS_SetPropertyUint32(ctx, branch_arr, static_cast<std::uint32_t>(ins[1]),
                                     JS_NewBool(ctx, res ? 1 : 0));
            }
            idx = res ? (idx + 1) : ins[5];
            continue;
        }
        if (op == 1) {
            // code 411 (Else)
            JSValue bv = JS_GetPropertyUint32(ctx, branch_arr, static_cast<std::uint32_t>(ins[1]));
            const bool is_explicit_false = JS_IsBool(bv) && (JS_ToBool(ctx, bv) == 0);
            JS_FreeValue(ctx, bv);
            idx = is_explicit_false ? (idx + 1) : ins[5];
            continue;
        }
        if (op == 5 || op == 6) {
            // code 119 jump (forward or backward) -> clear crossed _branch indents (vanilla jumpTo)
            // and yield 1 frame at target (vanilla MV 1.6.1).
            if (JS_IsObject(branch_arr) && ins[3] != 0) {
                std::uint32_t mask = static_cast<std::uint32_t>(ins[3]);
                while (mask != 0u) {
                    const std::uint32_t bit = static_cast<std::uint32_t>(std::countr_zero(mask));
                    JS_SetPropertyUint32(ctx, branch_arr, bit, JS_NULL);
                    mask &= (mask - 1u);
                }
            }
            const std::int32_t encoded = -(ins[2] + 1);
            JS_FreeValue(ctx, ab);
            return JS_NewInt32(ctx, encoded);
        }
        if (op == 8) {
            // code 121: no-op fast skip if EVERY switch in [a..b] already equals target bool
            const std::int32_t s0 = ins[2];
            const std::int32_t s1 = ins[3];
            const bool target = (ins[4] != 0);
            bool all_same = true;
            for (std::int32_t si = s0; si <= s1; ++si) {
                if (si > 0 && si < sw_lim) {
                    JSValue sv = JS_GetPropertyUint32(ctx, sw_data, static_cast<std::uint32_t>(si));
                    const bool cur = (JS_ToBool(ctx, sv) > 0);
                    JS_FreeValue(ctx, sv);
                    if (cur != target) {
                        all_same = false;
                        break;
                    }
                }
            }
            if (!all_same) break;
            ++idx;
            continue;
        }
        if (op == 9 || op == 10) {
            // code 122 (set to int32 const/var): no-op fast skip if EVERY var in [a..b] already equals val
            const std::int32_t v0 = ins[2];
            const std::int32_t v1 = ins[3];
            double target = 0.0;
            if (op == 9) {
                target = static_cast<double>(ins[4]);
            } else {
                if (!read_var_value_num(ins[4], target)) break;
                target = std::floor(target);
            }
            bool all_same = true;
            for (std::int32_t vi = v0; vi <= v1; ++vi) {
                if (vi > 0 && vi < var_lim) {
                    if (!dest_var_equals_num(vi, target)) {
                        all_same = false;
                        break;
                    }
                }
            }
            if (!all_same) break;
            ++idx;
            continue;
        }
        if (op == 11) {
            // code 234 (Tint Picture, dur<=1, wait=false): skip if picture absent or already at target tone
            if (!has_pics || !self || self->atoms_._tone == JS_ATOM_NULL) break;
            const std::int32_t pid = ins[1];
            if (pid <= 0) {
                ++idx;
                continue;
            }
            JSValue pic = JS_GetPropertyUint32(ctx, pics_arr, static_cast<std::uint32_t>(pid));
            if (JS_IsUndefined(pic) || JS_IsNull(pic)) {
                JS_FreeValue(ctx, pic);
                ++idx;
                continue;
            }
            bool is_noop = false;
            if (JS_IsObject(pic)) {
                JSValue td = JS_GetProperty(ctx, pic, self->atoms_._toneDuration);
                const std::int32_t tdur = js_to_i32(ctx, td, -1);
                JS_FreeValue(ctx, td);
                if (tdur == 0) {
                    JSValue ct = JS_GetProperty(ctx, pic, self->atoms_._tone);
                    if (JS_IsArray(ct)) {
                        JSValue c0 = JS_GetPropertyUint32(ctx, ct, 0u);
                        JSValue c1 = JS_GetPropertyUint32(ctx, ct, 1u);
                        JSValue c2 = JS_GetPropertyUint32(ctx, ct, 2u);
                        JSValue c3 = JS_GetPropertyUint32(ctx, ct, 3u);
                        double t0 = 0.0, t1 = 0.0, t2 = 0.0, t3 = 0.0;
                        if (JS_ToFloat64(ctx, &t0, c0) == 0 && JS_ToFloat64(ctx, &t1, c1) == 0 &&
                            JS_ToFloat64(ctx, &t2, c2) == 0 && JS_ToFloat64(ctx, &t3, c3) == 0 &&
                            t0 == static_cast<double>(ins[2]) && t1 == static_cast<double>(ins[3]) &&
                            t2 == static_cast<double>(ins[4]) && t3 == static_cast<double>(ins[5])) {
                            is_noop = true;
                        }
                        JS_FreeValue(ctx, c0);
                        JS_FreeValue(ctx, c1);
                        JS_FreeValue(ctx, c2);
                        JS_FreeValue(ctx, c3);
                    }
                    JS_FreeValue(ctx, ct);
                }
            }
            JS_FreeValue(ctx, pic);
            if (!is_noop) break;
            ++idx;
            continue;
        }
        if (op == 12 || op == 13) {
            // code 111 p0==12: (!)$gameScreen.picture(N) or (!)$gameScreen.picture($gameVariables.value(V))
            if (!has_pics) break;
            std::int32_t pid = 0;
            if (op == 12) {
                pid = ins[2];
            } else {
                double vd = 0.0;
                if (!read_var_value_num(ins[2], vd)) break;
                if (std::isfinite(vd) && vd >= 1.0 && vd <= 2147483647.0 && std::trunc(vd) == vd) {
                    pid = static_cast<std::int32_t>(vd);
                } else {
                    pid = 0;
                }
            }
            bool exists = false;
            if (pid > 0) {
                JSValue pic = JS_GetPropertyUint32(ctx, pics_arr, static_cast<std::uint32_t>(pid));
                exists = !JS_IsUndefined(pic) && !JS_IsNull(pic);
                JS_FreeValue(ctx, pic);
            }
            const bool res = (ins[3] != 0) ? exists : !exists;
            if (ins[6] != 0) {
                JS_SetPropertyUint32(ctx, branch_arr, static_cast<std::uint32_t>(ins[1]),
                                     JS_NewBool(ctx, res ? 1 : 0));
            }
            idx = res ? (idx + 1) : ins[5];
            continue;
        }
        if (op == 14) {
            // code 112 (Loop): advance to first command inside loop
            idx = ins[2];
            continue;
        }
        if (op == 15) {
            // code 413 (Repeat Above):
            // Every continuing opcode in js_fast_step_list (0..4, 8..15) is 100% state-pure
            // (writes/RNG/scripts/waits/breaks all exit to JS).
            // 1st hit at `idx`: record `idx` and jump to matching112 + 1 (stabilizes _branch).
            // 2nd hit at the SAME `idx` within one uninterrupted call: proves a full loop
            // iteration executed zero side effects -> yield 1 frame at matching112 (1:1 MV
            // checkFreeze yield semantics, never skipping the loop body condition).
            bool seen = false;
            for (int si = 0; si < seen_413_n; ++si) {
                if (seen_413_pc[si] == idx) {
                    seen = true;
                    break;
                }
            }
            if (seen) {
                if (self) ++self->last_step_perf_.interp_spin_yields;
                const std::int32_t encoded = -(ins[3] + 1); // decodes to matching112
                JS_FreeValue(ctx, ab);
                return JS_NewInt32(ctx, encoded);
            }
            if (seen_413_n >= 8) {
                break; // safe fallback to JS if >8 distinct 413s seen in one call
            }
            seen_413_pc[seen_413_n++] = idx;
            idx = ins[2]; // matching112 + 1
            continue;
        }
        // op == 7 (STOP) or unknown -> hand back to JS interpreter loop
        break;
    }

    JS_FreeValue(ctx, ab);
    return JS_NewInt32(ctx, idx);
}

void MvPixiBridge::register_native_bindings(JSContext* ctx, MvPixiBridge* self) {
    static const JSCFunctionListEntry kWinterFuncs[] = {
        JS_CFUNC_DEF("canvasCreate", 2, js_canvas_create),
        JS_CFUNC_DEF("canvasResize", 3, js_canvas_resize),
        JS_CFUNC_DEF("canvasLoadUrl", 2, js_canvas_load_url),
        JS_CFUNC_DEF("canvasLoadUrlAsync", 3, js_canvas_load_url_async),
        JS_CFUNC_DEF("canvasSave", 1, js_canvas_save),
        JS_CFUNC_DEF("canvasRestore", 1, js_canvas_restore),
        JS_CFUNC_DEF("canvasSetAlpha", 2, js_canvas_set_alpha),
        JS_CFUNC_DEF("canvasSetGco", 2, js_canvas_set_gco),
        JS_CFUNC_DEF("canvasSetTransform", 7, js_canvas_set_transform),
        JS_CFUNC_DEF("canvasSetFillCss", 2, js_canvas_set_fill_css),
        JS_CFUNC_DEF("canvasSetFillGrad", 6, js_canvas_set_fill_grad),
        JS_CFUNC_DEF("canvasSetStrokeCss", 2, js_canvas_set_stroke_css),
        JS_CFUNC_DEF("canvasSetLineWidth", 2, js_canvas_set_line_width),
        JS_CFUNC_DEF("canvasSetFont", 2, js_canvas_set_font),
        JS_CFUNC_DEF("canvasSetAlign", 2, js_canvas_set_align),
        JS_CFUNC_DEF("canvasSetBaseline", 2, js_canvas_set_baseline),
        JS_CFUNC_DEF("canvasClearRect", 5, js_canvas_clear_rect),
        JS_CFUNC_DEF("canvasFillRect", 5, js_canvas_fill_rect),
        JS_CFUNC_DEF("canvasStrokeRect", 5, js_canvas_stroke_rect),
        JS_CFUNC_DEF("canvasBeginPath", 1, js_canvas_begin_path),
        JS_CFUNC_DEF("canvasClosePath", 1, js_canvas_close_path),
        JS_CFUNC_DEF("canvasMoveTo", 3, js_canvas_move_to),
        JS_CFUNC_DEF("canvasLineTo", 3, js_canvas_line_to),
        JS_CFUNC_DEF("canvasRect", 5, js_canvas_rect),
        JS_CFUNC_DEF("canvasArc", 7, js_canvas_arc),
        JS_CFUNC_DEF("canvasClip", 1, js_canvas_clip),
        JS_CFUNC_DEF("canvasFill", 1, js_canvas_fill),
        JS_CFUNC_DEF("canvasStroke", 1, js_canvas_stroke),
        JS_CFUNC_DEF("canvasDrawImage", 11, js_canvas_draw_image),
        JS_CFUNC_DEF("canvasMeasureText", 2, js_canvas_measure_text),
        JS_CFUNC_DEF("canvasFillText", 5, js_canvas_fill_text),
        JS_CFUNC_DEF("canvasStrokeText", 5, js_canvas_stroke_text),
        JS_CFUNC_DEF("canvasGetAlphaPixel", 3, js_canvas_get_alpha_pixel),
        JS_CFUNC_DEF("canvasGetPixel", 3, js_canvas_get_pixel),
        JS_CFUNC_DEF("canvasGetImageData", 5, js_canvas_get_image_data),
        JS_CFUNC_DEF("canvasPutImageData", 6, js_canvas_put_image_data),
        JS_CFUNC_DEF("canvasAdjustTone", 4, js_canvas_adjust_tone),
        JS_CFUNC_DEF("canvasRotateHue", 2, js_canvas_rotate_hue),
        JS_CFUNC_DEF("canvasBlur", 1, js_canvas_blur),
        JS_CFUNC_DEF("canvasToDataURL", 3, js_canvas_to_data_url),
        JS_CFUNC_DEF("canvasMarkDirty", 1, js_canvas_mark_dirty),

        JS_CFUNC_DEF("vfsReadText", 1, js_vfs_read_text),
        JS_CFUNC_DEF("vfsReadBinary", 1, js_vfs_read_binary),
        JS_CFUNC_DEF("vfsImageExists", 1, js_vfs_image_exists),
        JS_CFUNC_DEF("imagePrefetch", 1, js_image_prefetch),
        JS_CFUNC_DEF("evalScript", 1, js_eval_script),
        JS_CFUNC_DEF("loadFont", 2, js_load_font),

        JS_CFUNC_DEF("audioCreate", 2, js_audio_create),
        JS_CFUNC_DEF("audioDestroy", 1, js_audio_destroy),
        JS_CFUNC_DEF("audioPlay", 6, js_audio_play),
        JS_CFUNC_DEF("audioStop", 1, js_audio_stop),
        JS_CFUNC_DEF("audioSetParams", 4, js_audio_set_params),
        JS_CFUNC_DEF("audioFadeIn", 2, js_audio_fade_in),
        JS_CFUNC_DEF("audioFadeOut", 2, js_audio_fade_out),
        JS_CFUNC_DEF("audioSetMasterVolume", 1, js_audio_set_master_vol),
        JS_CFUNC_DEF("audioIsReady", 1, js_audio_is_ready),
        JS_CFUNC_DEF("audioIsPlaying", 1, js_audio_is_playing),
        JS_CFUNC_DEF("audioSeek", 1, js_audio_seek),

        JS_CFUNC_DEF("storageGet", 1, js_storage_get),
        JS_CFUNC_DEF("storageSet", 2, js_storage_set),
        JS_CFUNC_DEF("storageRemove", 1, js_storage_remove),

        JS_CFUNC_DEF("inputFormPrompt", 2, js_input_form_prompt),
        JS_CFUNC_DEF("snapStage", 4, js_snap_stage),
        JS_CFUNC_DEF("recordStage", 1, js_record_stage),
        JS_CFUNC_DEF("nowMs", 0, js_now_ms),
        JS_CFUNC_DEF("epochMs", 0, js_epoch_ms),
        JS_CFUNC_DEF("setTimeout", 2, js_set_timeout),
        JS_CFUNC_DEF("setInterval", 2, js_set_interval),
        JS_CFUNC_DEF("clearTimer", 1, js_clear_timer),
        JS_CFUNC_DEF("raf", 1, js_raf),
        JS_CFUNC_DEF("cancelRaf", 1, js_cancel_raf),
        JS_CFUNC_DEF("log", 2, js_log),
        JS_CFUNC_DEF("transformText", 1, js_transform_text),
        JS_CFUNC_DEF("setPccInvalidSwitch", 1, js_set_pcc_invalid_switch),
        JS_CFUNC_DEF("tuneGc", 1, js_tune_gc),
        JS_CFUNC_DEF("boostScope", 2, js_boost_scope),
        JS_CFUNC_DEF("fastStepList", 9, js_fast_step_list),
        JS_CFUNC_DEF("lzCompressToBase64", 1, js_lz_compress_to_base64),
        JS_CFUNC_DEF("lzDecompressFromBase64", 1, js_lz_decompress_from_base64),
    };

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, obj, kWinterFuncs,
                               static_cast<int>(sizeof(kWinterFuncs) / sizeof(kWinterFuncs[0])));
    JS_SetPropertyStr(ctx, obj, "fullRamMode", (self && self->full_ram_mode_) ? JS_TRUE : JS_FALSE);
    JS_SetPropertyStr(ctx, global, "__winter", obj);
    JS_FreeValue(ctx, global);
}

} // namespace winter::mv
