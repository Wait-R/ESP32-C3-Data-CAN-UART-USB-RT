/* util.js — 通用工具：DOM、格式化、CRC、toast */
(function (global) {
  "use strict";

  const $ = (sel, root) => (root || document).querySelector(sel);
  const $$ = (sel, root) => Array.from((root || document).querySelectorAll(sel));

  function el(tag, attrs, children) {
    const node = document.createElement(tag);
    if (attrs) {
      for (const [k, v] of Object.entries(attrs)) {
        if (v == null || v === false) continue;
        if (k === "class") node.className = v;
        else if (k === "text") node.textContent = v;
        else if (k === "html") node.innerHTML = v;
        else if (k === "dataset") Object.assign(node.dataset, v);
        else if (k.startsWith("on") && typeof v === "function") node.addEventListener(k.slice(2).toLowerCase(), v);
        else node.setAttribute(k, v === true ? "" : String(v));
      }
    }
    if (children != null) {
      const list = Array.isArray(children) ? children : [children];
      for (const c of list) {
        if (c == null || c === false) continue;
        node.append(c instanceof Node ? c : document.createTextNode(String(c)));
      }
    }
    return node;
  }

  function esc(s) {
    return String(s == null ? "" : s)
      .replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;").replace(/'/g, "&#39;");
  }

  const HEX = "0123456789ABCDEF";

  function toHex(bytes, sep) {
    const s = sep == null ? " " : sep;
    const out = new Array(bytes.length);
    for (let i = 0; i < bytes.length; i++) {
      const b = bytes[i] & 0xff;
      out[i] = HEX[b >> 4] + HEX[b & 0x0f];
    }
    return out.join(s);
  }

  function parseHex(text) {
    if (text == null) throw new Error("HEX 内容为空");
    const cleaned = String(text).replace(/0x/gi, " ").trim();
    if (!cleaned) throw new Error("HEX 内容为空");
    const parts = cleaned.split(/[\s,;:_-]+/).filter(Boolean);
    const out = new Uint8Array(parts.length);
    parts.forEach((p, i) => {
      if (!/^[0-9a-fA-F]{1,2}$/.test(p)) throw new Error("非法字节: " + p);
      out[i] = parseInt(p, 16);
    });
    return out;
  }

  function hexPreview(bytes, max) {
    const n = max == null ? 24 : max;
    if (bytes.length <= n) return toHex(bytes);
    return toHex(bytes.subarray(0, n)) + " … (" + bytes.length + "B)";
  }

  function concatBytes(list) {
    let len = 0;
    for (const b of list) len += b.length;
    const out = new Uint8Array(len);
    let off = 0;
    for (const b of list) { out.set(b, off); off += b.length; }
    return out;
  }

  function textToBytes(s) {
    return new TextEncoder().encode(s);
  }

  /* 把“像字节”的东西统一成 Uint8Array：Uint8Array / 数组 / 数字 / 字符串 / DataView */
  function newBytes(x) {
    if (x instanceof Uint8Array) return x;
    if (x instanceof ArrayBuffer) return new Uint8Array(x);
    if (ArrayBuffer.isView(x)) return new Uint8Array(x.buffer, x.byteOffset, x.byteLength);
    if (typeof x === "number") return new Uint8Array([x & 0xff]);
    if (typeof x === "string") return textToBytes(x);
    if (Array.isArray(x)) return new Uint8Array(x);
    return new Uint8Array(0);
  }

  function bytesToText(bytes) {
    return new TextDecoder("utf-8", { fatal: false }).decode(bytes);
  }

  function crc16Modbus(bytes) {
    let crc = 0xffff;
    for (let i = 0; i < bytes.length; i++) {
      crc ^= bytes[i];
      for (let b = 0; b < 8; b++) {
        crc = (crc & 1) ? ((crc >>> 1) ^ 0xa001) : (crc >>> 1);
      }
    }
    return crc & 0xffff;
  }

  function crc8Atm(bytes) {
    let crc = 0x00;
    for (let i = 0; i < bytes.length; i++) {
      crc ^= bytes[i];
      for (let b = 0; b < 8; b++) crc = (crc & 0x80) ? (((crc << 1) ^ 0x07) & 0xff) : ((crc << 1) & 0xff);
    }
    return crc;
  }

  function sum8(bytes) {
    let s = 0;
    for (let i = 0; i < bytes.length; i++) s = (s + bytes[i]) & 0xff;
    return s;
  }

  function xor8(bytes) {
    let x = 0;
    for (let i = 0; i < bytes.length; i++) x ^= bytes[i];
    return x;
  }

  function u16be(n) { return [(n >> 8) & 0xff, n & 0xff]; }
  function u16le(n) { return [n & 0xff, (n >> 8) & 0xff]; }
  function u32le(n) { return [n & 0xff, (n >>> 8) & 0xff, (n >>> 16) & 0xff, (n >>> 24) & 0xff]; }
  function u32be(n) { return [(n >>> 24) & 0xff, (n >>> 16) & 0xff, (n >>> 8) & 0xff, n & 0xff]; }
  function readU16be(b, o) { return ((b[o] << 8) | b[o + 1]) & 0xffff; }
  function readU16le(b, o) { return (b[o] | (b[o + 1] << 8)) & 0xffff; }
  function readU32le(b, o) { return (b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24)) >>> 0; }
  function readI32le(b, o) {
    const v = readU32le(b, o);
    return v > 0x7fffffff ? v - 0x100000000 : v;
  }

  function fmt(n, digits) {
    if (n == null || Number.isNaN(n)) return "—";
    const d = digits == null ? 1 : digits;
    if (Math.abs(n) >= 1000) return n.toFixed(0);
    return n.toFixed(d);
  }

  function fmtBytes(n) {
    if (n == null || Number.isNaN(n)) return "—";
    if (n < 1024) return n.toFixed(0) + " B";
    if (n < 1024 * 1024) return (n / 1024).toFixed(1) + " KB";
    return (n / 1024 / 1024).toFixed(2) + " MB";
  }

  function fmtRate(n) {
    if (n == null || Number.isNaN(n)) return "—";
    if (n < 1024) return n.toFixed(0) + " B/s";
    return (n / 1024).toFixed(1) + " KB/s";
  }

  function fmtDuration(ms) {
    if (ms == null) return "—";
    if (ms < 1000) return Math.round(ms) + " ms";
    const s = ms / 1000;
    if (s < 60) return s.toFixed(s < 10 ? 2 : 1) + " s";
    const m = Math.floor(s / 60);
    if (m < 60) return m + "m " + Math.round(s % 60) + "s";
    const h = Math.floor(m / 60);
    return h + "h " + (m % 60) + "m";
  }

  function clock(ts) {
    const d = ts ? new Date(ts) : new Date();
    const p = (v, n) => String(v).padStart(n || 2, "0");
    return p(d.getHours()) + ":" + p(d.getMinutes()) + ":" + p(d.getSeconds()) + "." + p(d.getMilliseconds(), 3);
  }

  function nowIso() { return new Date().toISOString(); }

  function clamp(v, lo, hi) { return Math.min(hi, Math.max(lo, v)); }

  function lerp(a, b, t) { return a + (b - a) * t; }

  class Ewma {
    constructor(tauMs) { this.tau = tauMs || 1000; this.value = null; this.t = 0; }
    push(x, t) {
      const now = t == null ? performance.now() : t;
      if (this.value == null) { this.value = x; this.t = now; return this.value; }
      const dt = Math.max(1, now - this.t);
      const a = 1 - Math.exp(-dt / this.tau);
      this.value += (x - this.value) * a;
      this.t = now;
      return this.value;
    }
    decay(t) {
      const now = t == null ? performance.now() : t;
      if (this.value == null) return 0;
      const dt = Math.max(0, now - this.t);
      const a = 1 - Math.exp(-dt / this.tau);
      this.value *= (1 - a);
      this.t = now;
      return this.value;
    }
    reset() { this.value = null; this.t = 0; }
  }

  function download(name, text, mime) {
    const blob = new Blob([text], { type: mime || "text/plain;charset=utf-8" });
    const url = URL.createObjectURL(blob);
    const a = el("a", { href: url, download: name });
    document.body.append(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 4000);
  }

  function toast(message, kind, ms) {
    const host = document.getElementById("toastHost");
    if (!host) return;
    const node = el("div", { class: "toast " + (kind || ""), text: message });
    host.append(node);
    const ttl = ms || (kind === "err" ? 5200 : 2800);
    setTimeout(() => {
      node.classList.add("leaving");
      setTimeout(() => node.remove(), 240);
    }, ttl);
  }

  function debounce(fn, wait) {
    let t = 0;
    return function (...args) {
      clearTimeout(t);
      t = setTimeout(() => fn.apply(this, args), wait || 120);
    };
  }

  function uid() {
    return "x" + Math.random().toString(36).slice(2, 9);
  }

  /* 复制到剪贴板。
     两条路径都不可靠：navigator.clipboard 需要安全上下文（HTTPS / localhost）且
     常在无用户手势时被拒；execCommand 已废弃但仍是 file:// 下唯一可用的路。
     所以先试新版，失败再降级，两条都不行就如实抛错让调用方提示用户。 */
  function copyText(text) {
    const legacy = () => {
      const ta = el("textarea", { style: "position:fixed;top:-9999px;opacity:0" });
      ta.value = text;
      document.body.append(ta);
      ta.select();
      let ok = false;
      try { ok = document.execCommand("copy"); } catch (e) { ok = false; }
      ta.remove();
      if (!ok) throw new Error("浏览器拒绝了复制操作（需要 HTTPS 或手动选择复制）");
      return text;
    };

    if (navigator.clipboard && navigator.clipboard.writeText) {
      return navigator.clipboard.writeText(text).then(
        () => text,
        () => legacy()          // 权限被拒 → 退回旧路
      );
    }
    return new Promise((resolve) => resolve(legacy()));
  }

  global.U = {
    $, $$, el, esc, toHex, parseHex, hexPreview, concatBytes, textToBytes, newBytes, bytesToText,
    crc16Modbus, crc8Atm, sum8, xor8,
    u16be, u16le, u32le, u32be, readU16be, readU16le, readU32le, readI32le,
    fmt, fmtBytes, fmtRate, fmtDuration, clock, nowIso, clamp, lerp, Ewma,
    download, toast, debounce, uid, copyText
  };
})(window);
