/* charts.js — 轻量 Canvas 折线图（多曲线、时间窗、自动量程、高 DPI） */
(function (global) {
  "use strict";

  const U = global.U;

  class LineChart {
    constructor(canvas, opts) {
      this.canvas = canvas;
      this.ctx = canvas.getContext("2d");
      this.opts = Object.assign({
        maxPoints: 900,
        windowMs: 60000,
        series: [],
        yMin: null,
        yMax: null,
        autoScale: true,
        unit: "",
        gridLines: 4,
        fill: true,
        timeAxis: true,
        // 采样不足时自动收窄时间窗，避免几十个点全挤在右边缘
        adaptiveWindow: true,
        minWindowMs: 8000
      }, opts || {});
      this.series = this.opts.series.map((s) => ({
        key: s.key, name: s.name || s.key, color: s.color || "#0f766e", data: []
      }));
      this.raf = 0;
      this.dirty = true;
      this._resize();
      this._onResize = () => { this._resize(); this.draw(); };
      window.addEventListener("resize", this._onResize);
    }

    _resize() {
      const rect = this.canvas.getBoundingClientRect();
      const dpr = Math.min(2.5, global.devicePixelRatio || 1);
      const w = Math.max(160, rect.width || this.canvas.clientWidth || 320);
      const h = Math.max(90, rect.height || this.canvas.clientHeight || 160);
      this.canvas.width = Math.round(w * dpr);
      this.canvas.height = Math.round(h * dpr);
      this.ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
      this.w = w;
      this.h = h;
      this.dirty = true;
    }

    push(value, t, key) {
      if (value == null || Number.isNaN(value)) return;
      const ts = t == null ? performance.now() : t;
      const target = key ? this.series.find((s) => s.key === key) : this.series[0];
      if (!target) return;

      /* 数据必须按时间单调递增 —— 折线是按数组顺序连的，一旦混进一个更早的点，
         图上就会从最新点直接拉一条长直线回到那个旧点（看起来像「首尾被连起来」）。
         调用方（seed + 增量补点）难免重复投喂，所以在这一层兜住：
         乱序点直接丢，同时间戳的点就地更新。 */
      const last = target.data[target.data.length - 1];
      if (last && ts < last.t) return;
      if (last && ts === last.t) {
        last.v = value;
        this.dirty = true;
        this._schedule();
        return;
      }

      target.data.push({ t: ts, v: value });
      const cutoff = ts - this.opts.windowMs;
      while (target.data.length && target.data[0].t < cutoff) target.data.shift();
      while (target.data.length > this.opts.maxPoints) target.data.shift();
      for (const s of this.series) {
        if (s !== target) while (s.data.length && s.data[0].t < cutoff) s.data.shift();
      }
      this.dirty = true;
      this._schedule();
    }

    _schedule() {
      if (this.raf) return;
      this.raf = requestAnimationFrame(() => {
        this.raf = 0;
        if (this.dirty) { this.dirty = false; this.draw(); }
      });
    }

    clear() {
      for (const s of this.series) s.data.length = 0;
      this.dirty = true;
      this.draw();
    }

    /* 实际绘制用的时间窗：数据太少时收窄，等数据攒够再回到全窗 */
    _window(tNow) {
      const full = this.opts.windowMs;
      if (!this.opts.adaptiveWindow) return full;
      let oldest = Infinity;
      for (const s of this.series) {
        if (!s.data.length) continue;
        if (s.data[0].t < oldest) oldest = s.data[0].t;
      }
      if (!isFinite(oldest)) return Math.min(full, this.opts.minWindowMs);
      const span = Math.max(0, tNow - oldest) * 1.25 + 1200;
      return Math.min(full, Math.max(this.opts.minWindowMs, span));
    }

    draw() {
      const ctx = this.ctx;
      const w = this.w, h = this.h;
      if (!w || !h) return;
      ctx.clearRect(0, 0, w, h);
      const style = getComputedStyle(document.documentElement);
      const lineCol = style.getPropertyValue("--line").trim() || "#d7dde4";
      const mutedCol = style.getPropertyValue("--muted").trim() || "#596674";
      const textCol = style.getPropertyValue("--text").trim() || "#17202a";
      const accent = style.getPropertyValue("--accent").trim() || "#0f766e";

      const padL = 44, padR = 10, padT = 10, padB = this.opts.timeAxis ? 20 : 8;
      const plotW = Math.max(10, w - padL - padR);
      const plotH = Math.max(10, h - padT - padB);
      const tNow = performance.now();
      const win = this._window(tNow);
      const tMin = tNow - win;
      const tMax = tNow + 250;

      let vMin = Infinity, vMax = -Infinity;
      for (const s of this.series) {
        for (const p of s.data) {
          if (p.t < tMin) continue;
          if (p.v < vMin) vMin = p.v;
          if (p.v > vMax) vMax = p.v;
        }
      }
      if (this.opts.yMin != null) vMin = this.opts.yMin;
      if (this.opts.yMax != null) vMax = this.opts.yMax;
      const hasPoints = isFinite(vMin) && isFinite(vMax);
      if (!hasPoints) { vMin = 0; vMax = 100; }
      if (this.opts.autoScale && this.opts.yMin == null && this.opts.yMax == null) {
        if (vMax - vMin < 1e-9) { vMin = vMin - 1; vMax = vMax + 1; }
        const pad = (vMax - vMin) * 0.12;
        vMin -= pad; vMax += pad;
        if (vMin > 0 && vMin < (vMax - vMin)) vMin = Math.max(0, vMin);
      }
      if (vMax <= vMin) vMax = vMin + 1;

      const x = (t) => padL + ((t - tMin) / (tMax - tMin)) * plotW;
      const y = (v) => padT + plotH - ((v - vMin) / (vMax - vMin)) * plotH;

      // 网格 + 纵轴刻度
      ctx.lineWidth = 1;
      ctx.font = "10px " + (style.getPropertyValue("--mono").trim() || "monospace");
      ctx.textBaseline = "middle";
      const rows = this.opts.gridLines;
      for (let i = 0; i <= rows; i++) {
        const vy = padT + (plotH * i) / rows;
        const val = vMax - ((vMax - vMin) * i) / rows;
        ctx.strokeStyle = lineCol;
        ctx.globalAlpha = 0.75;
        ctx.beginPath();
        ctx.moveTo(padL, Math.round(vy) + 0.5);
        ctx.lineTo(padL + plotW, Math.round(vy) + 0.5);
        ctx.stroke();
        ctx.globalAlpha = 1;
        ctx.fillStyle = mutedCol;
        ctx.textAlign = "right";
        const label = Math.abs(val) >= 1000 ? val.toFixed(0) : Math.abs(val) >= 10 ? val.toFixed(1) : val.toFixed(2);
        if (hasPoints) ctx.fillText(label, padL - 6, vy);
      }

      // 没有数据时给一句提示，别显示一排无意义的刻度
      if (!hasPoints) {
        ctx.fillStyle = mutedCol;
        ctx.globalAlpha = 0.75;
        ctx.textAlign = "center";
        ctx.font = "12px Inter, 'Segoe UI', 'PingFang SC', 'Microsoft YaHei', sans-serif";
        ctx.fillText("等待数据…", padL + plotW / 2, padT + plotH / 2);
        ctx.globalAlpha = 1;
        ctx.font = "10px " + (style.getPropertyValue("--mono").trim() || "monospace");
      }

      // 时间轴刻度
      if (this.opts.timeAxis) {
        ctx.textAlign = "center";
        ctx.fillStyle = mutedCol;
        const ticks = 4;
        for (let i = 0; i <= ticks; i++) {
          const tx = padL + (plotW * i) / ticks;
          const tt = tMin + ((tMax - tMin) * i) / ticks;
          const ago = (tNow - tt) / 1000;
          const label = ago <= 0.5 ? "现在" : "-" + ago.toFixed(0) + "s";
          ctx.fillText(label, tx, h - padB / 2);
        }
      }

      // 曲线
      for (const s of this.series) {
        const pts = s.data.filter((p) => p.t >= tMin);
        if (!pts.length) continue;
        if (this.opts.fill && this.series.length === 1) {
          ctx.beginPath();
          ctx.moveTo(x(pts[0].t), padT + plotH);
          for (const p of pts) ctx.lineTo(x(p.t), y(p.v));
          ctx.lineTo(x(pts[pts.length - 1].t), padT + plotH);
          ctx.closePath();
          const grad = ctx.createLinearGradient(0, padT, 0, padT + plotH);
          grad.addColorStop(0, this._alpha(s.color, 0.22));
          grad.addColorStop(1, this._alpha(s.color, 0.01));
          ctx.fillStyle = grad;
          ctx.fill();
        }
        ctx.beginPath();
        ctx.strokeStyle = s.color || accent;
        ctx.lineWidth = 1.8;
        ctx.lineJoin = "round";
        pts.forEach((p, i) => {
          const px = x(p.t), py = y(p.v);
          if (i === 0) ctx.moveTo(px, py); else ctx.lineTo(px, py);
        });
        ctx.stroke();
        // 末点
        const last = pts[pts.length - 1];
        ctx.beginPath();
        ctx.arc(x(last.t), y(last.v), 2.6, 0, Math.PI * 2);
        ctx.fillStyle = s.color || accent;
        ctx.fill();
        // 末值标签
        ctx.font = "600 10px " + (style.getPropertyValue("--mono").trim() || "monospace");
        ctx.fillStyle = s.color || accent;
        ctx.textAlign = "right";
        ctx.textBaseline = "bottom";
        const tag = last.v.toFixed(Math.abs(last.v) >= 100 ? 0 : 1) + (this.opts.unit ? " " + this.opts.unit : "");
        ctx.fillText(tag, padL + plotW, Math.max(padT + 9, y(last.v) - 4));
        ctx.textBaseline = "middle";
      }
      ctx.fillStyle = textCol;
    }

    _alpha(hex, a) {
      const c = (hex || "#0f766e").replace("#", "");
      if (c.length !== 6) return "rgba(15,118,110," + a + ")";
      const r = parseInt(c.slice(0, 2), 16), g = parseInt(c.slice(2, 4), 16), b = parseInt(c.slice(4, 6), 16);
      return "rgba(" + r + "," + g + "," + b + "," + a + ")";
    }

    destroy() {
      window.removeEventListener("resize", this._onResize);
      if (this.raf) cancelAnimationFrame(this.raf);
    }
  }

  /* 迷你 sparkline：传入数组即可 */
  function sparkline(canvas, values, color) {
    const ctx = canvas.getContext("2d");
    const dpr = Math.min(2, global.devicePixelRatio || 1);
    const rect = canvas.getBoundingClientRect();
    const w = Math.max(40, rect.width || canvas.clientWidth || 120);
    const h = Math.max(16, rect.height || canvas.clientHeight || 34);
    canvas.width = Math.round(w * dpr);
    canvas.height = Math.round(h * dpr);
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, w, h);
    if (!values || values.length < 2) return;
    const col = color || getComputedStyle(document.documentElement).getPropertyValue("--accent").trim() || "#0f766e";
    let lo = Math.min(...values), hi = Math.max(...values);
    if (hi - lo < 1e-9) { hi += 1; lo -= 1; }
    ctx.beginPath();
    values.forEach((v, i) => {
      const px = (i / (values.length - 1)) * w;
      const py = h - 2 - ((v - lo) / (hi - lo)) * (h - 4);
      if (i === 0) ctx.moveTo(px, py); else ctx.lineTo(px, py);
    });
    ctx.strokeStyle = col;
    ctx.lineWidth = 1.4;
    ctx.lineJoin = "round";
    ctx.stroke();
    ctx.lineTo(w, h);
    ctx.lineTo(0, h);
    ctx.closePath();
    ctx.fillStyle = col.replace("#", "").length === 6
      ? "rgba(" + parseInt(col.slice(1, 3), 16) + "," + parseInt(col.slice(3, 5), 16) + "," + parseInt(col.slice(5, 7), 16) + ",0.12)"
      : "rgba(15,118,110,0.12)";
    ctx.fill();
  }

  global.Charts = { LineChart, sparkline };
})(window);
