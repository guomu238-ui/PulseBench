(() => {
  "use strict";

  const SVG_NS = "http://www.w3.org/2000/svg";
  const DEFAULT_BUCKETS = ["<1ms", "1-5ms", "5-10ms", "10-50ms", ">50ms"];

  const MODE_LABELS = {
    run: "持续压测",
    qps: "恒定 QPS",
    suite: "梯度压测"
  };

  const REASON_TRANSLATIONS = {
    "no requests completed": "未完成任何请求",
    "no successful requests completed": "无成功完成的请求",
    "invalid thresholds": "门禁阈值配置非法",
    "non-finite summary metrics": "统计指标包含非有限数值",
    "P99 latency exceeds threshold": "P99 尾延迟超出阈值上限",
    "error rate exceeds threshold": "请求错误率超出阈值上限",
    "QPS below minimum": "吞吐量 QPS 低于最低门禁要求"
  };

  const state = {
    report: null,
    history: [],
    sourceLabel: "加载中..."
  };

  function el(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text !== undefined && text !== null) node.textContent = String(text);
    return node;
  }

  function svgEl(tag, attrs) {
    const node = document.createElementNS(SVG_NS, tag);
    if (attrs) {
      for (const [key, value] of Object.entries(attrs)) {
        node.setAttribute(key, String(value));
      }
    }
    return node;
  }

  function clearNode(node) {
    while (node && node.firstChild) {
      node.removeChild(node.firstChild);
    }
  }

  function num(value, fallback = 0) {
    const parsed = Number(value);
    return Number.isFinite(parsed) ? parsed : fallback;
  }

  function str(value, fallback = "-") {
    return typeof value === "string" && value.length > 0 ? value : fallback;
  }

  function formatMode(mode) {
    const key = str(mode, "run").toLowerCase();
    return MODE_LABELS[key] || key.toUpperCase();
  }

  function translateReason(reason) {
    const raw = str(reason, "未通过性能门禁");
    if (REASON_TRANSLATIONS[raw]) return REASON_TRANSLATIONS[raw];
    const match = raw.match(/^scaling step connections=(\d+) failed: (.+)$/);
    if (match) {
      const subReasons = match[2].split("; ").map((part) => REASON_TRANSLATIONS[part] || part).join("；");
      return `并发档位 ${match[1]} 未通过门禁：${subReasons}`;
    }
    return raw;
  }

  function fmtInt(value) {
    return Math.round(num(value)).toLocaleString("en-US");
  }

  function fmtFixed(value, digits = 2) {
    return num(value).toFixed(digits);
  }

  function fmtQps(value) {
    const v = num(value);
    if (v >= 1000) return v.toLocaleString("en-US", { maximumFractionDigits: 1 });
    return v.toFixed(1);
  }

  function fmtPct(rate) {
    return `${(num(rate) * 100).toFixed(3)}%`;
  }

  function fmtMs(value) {
    const v = num(value);
    if (v >= 100) return `${v.toFixed(1)} ms`;
    if (v >= 10) return `${v.toFixed(2)} ms`;
    return `${v.toFixed(3)} ms`;
  }

  // Tooltip controller (strictly DOM-built via textContent)
  const tooltipEl = document.getElementById("chart-tooltip");

  function showTooltip(event, title, rows) {
    clearNode(tooltipEl);
    tooltipEl.appendChild(el("div", "tooltip-title", title));
    for (const [label, value] of rows) {
      const row = el("div", "tooltip-row");
      row.appendChild(el("span", "", label));
      row.appendChild(el("strong", "", value));
      tooltipEl.appendChild(row);
    }
    tooltipEl.classList.remove("hidden");
    moveTooltip(event);
  }

  function moveTooltip(event) {
    if (tooltipEl.classList.contains("hidden")) return;
    const pad = 14;
    const rect = tooltipEl.getBoundingClientRect();
    let x = event.clientX + pad;
    let y = event.clientY + pad;
    if (x + rect.width > window.innerWidth - 8) x = event.clientX - rect.width - pad;
    if (y + rect.height > window.innerHeight - 8) y = event.clientY - rect.height - pad;
    tooltipEl.style.left = `${Math.max(8, x)}px`;
    tooltipEl.style.top = `${Math.max(8, y)}px`;
  }

  function hideTooltip() {
    tooltipEl.classList.add("hidden");
  }

  // Theme management
  function initTheme() {
    const toggleBtn = document.getElementById("theme-toggle");
    let saved = "dark";
    try {
      const stored = window.localStorage.getItem("pulsebench-theme");
      if (stored === "light" || stored === "dark") saved = stored;
    } catch (_) {
      // Ignore storage access restrictions on file:// origins.
    }
    applyTheme(saved);
    toggleBtn.addEventListener("click", () => {
      const next = document.documentElement.getAttribute("data-theme") === "dark" ? "light" : "dark";
      applyTheme(next);
      try {
        window.localStorage.setItem("pulsebench-theme", next);
      } catch (_) {
        // Ignore storage errors.
      }
    });
  }

  function applyTheme(theme) {
    document.documentElement.setAttribute("data-theme", theme);
    const toggleBtn = document.getElementById("theme-toggle");
    if (toggleBtn) toggleBtn.textContent = theme === "dark" ? "浅色模式" : "深色模式";
  }

  // Data normalization
  function isValidReport(obj) {
    return Boolean(obj && typeof obj === "object" && obj.meta && obj.summary && obj.gate);
  }

  function extractHistoryRuns(historyObj) {
    if (historyObj && Array.isArray(historyObj.runs)) return historyObj.runs;
    if (Array.isArray(historyObj)) return historyObj;
    return [];
  }

  async function loadInitialData() {
    const isFileProtocol = window.location.protocol === "file:";
    const bundle = window.PULSEBENCH_BUNDLE && typeof window.PULSEBENCH_BUNDLE === "object"
      ? window.PULSEBENCH_BUNDLE
      : null;

    if (!isFileProtocol) {
      try {
        const [reportRes, historyRes] = await Promise.all([
          fetch("./data/report.json", { cache: "no-store" }),
          fetch("./data/history.json", { cache: "no-store" }).catch(() => null)
        ]);
        if (reportRes && reportRes.ok) {
          const report = await reportRes.json();
          let historyRuns = [];
          if (historyRes && historyRes.ok) {
            const historyJson = await historyRes.json();
            historyRuns = extractHistoryRuns(historyJson);
          } else if (bundle) {
            historyRuns = extractHistoryRuns(bundle.history);
          }
          if (isValidReport(report)) {
            setData(report, historyRuns, "HTTP 实时 JSON");
            return;
          }
        }
      } catch (_) {
        // Fall through cleanly to offline bundle if HTTP fetch is unavailable.
      }
    }

    if (bundle && isValidReport(bundle.report)) {
      setData(bundle.report, extractHistoryRuns(bundle.history), isFileProtocol ? "离线数据包 (file://)" : "内置数据包");
      return;
    }

    showEmptyState(
      "在 dashboard/data/ 下未找到真实压测报告。请执行带 --out-dir dashboard/data 参数的 PulseBench 命令，或点击右上角导入本地 report.json。"
    );
  }

  function setupFileLoader() {
    const input = document.getElementById("json-file-input");
    input.addEventListener("change", (event) => {
      const file = event.target.files && event.target.files[0];
      if (!file) return;
      const reader = new FileReader();
      reader.onload = () => {
        try {
          const parsed = JSON.parse(String(reader.result || ""));
          if (isValidReport(parsed)) {
            setData(parsed, state.history, `已导入: ${file.name}`);
          } else if (parsed && isValidReport(parsed.report)) {
            setData(parsed.report, extractHistoryRuns(parsed.history), `已导入: ${file.name}`);
          } else {
            showEmptyState(`文件「${file.name}」不符合 PulseBench report.json 数据契约格式。`);
          }
        } catch (err) {
          showEmptyState(`无法解析「${file.name}」: ${err.message}`);
        }
      };
      reader.readAsText(file);
      input.value = "";
    });
  }

  function showEmptyState(message) {
    document.getElementById("dashboard-main").classList.add("hidden");
    const emptyEl = document.getElementById("empty-state");
    emptyEl.classList.remove("hidden");
    document.getElementById("empty-reason").textContent = message;
    const badge = document.getElementById("source-badge");
    badge.textContent = "等待数据";
    badge.className = "pill pill-warn";
  }

  function setData(report, historyRuns, sourceLabel) {
    state.report = report;
    state.history = Array.isArray(historyRuns) ? historyRuns : [];
    state.sourceLabel = sourceLabel;
    document.getElementById("empty-state").classList.add("hidden");
    document.getElementById("dashboard-main").classList.remove("hidden");
    const badge = document.getElementById("source-badge");
    badge.textContent = sourceLabel;
    badge.className = "pill pill-accent";
    renderAll();
  }

  function renderAll() {
    const report = state.report;
    if (!report) return;
    renderMetaAndGate(report);
    renderKpis(report, state.history);
    renderScalingChart(report);
    renderBucketsAndLadder(report);
    renderErrors(report);
    renderComparison(state.history, report);
    renderHistory(state.history, report);
  }

  function renderMetaAndGate(report) {
    const meta = report.meta || {};
    const gate = report.gate || {};
    const summary = report.summary || {};
    const passed = Boolean(gate.passed);

    const gatePill = document.getElementById("gate-pill");
    gatePill.textContent = passed ? "门禁通过" : "门禁未通过";
    gatePill.className = passed ? "pill pill-pass" : "pill pill-fail";

    const methodPill = document.getElementById("method-pill");
    const methodText = str(meta.method, "GET").toUpperCase();
    methodPill.textContent = methodText;
    methodPill.className = methodText === "POST" ? "pill pill-warn" : "pill pill-accent";

    document.getElementById("mode-pill").textContent = formatMode(meta.mode);
    document.getElementById("engine-pill").textContent = str(meta.engine, "PulseBench C++20");
    document.getElementById("platform-pill").textContent = str(meta.platform, "未知平台");
    document.getElementById("meta-target").textContent = str(meta.target_url);
    document.getElementById("meta-run-id").textContent = str(meta.run_id);
    document.getElementById("meta-started").textContent = str(meta.started_at);
    document.getElementById("meta-threads").textContent = fmtInt(meta.threads);
    document.getElementById("meta-connections").textContent = fmtInt(meta.connections);
    document.getElementById("meta-duration").textContent = `${fmtFixed(meta.duration_sec, 2)} s`;
    document.getElementById("meta-connects").textContent = meta.total_connects !== undefined
      ? fmtInt(meta.total_connects)
      : "-";

    const banner = document.getElementById("gate-banner");
    banner.classList.toggle("is-fail", !passed);
    document.getElementById("gate-title").textContent = passed
      ? "性能阈值门禁已通过"
      : "性能阈值门禁未通过";

    const checksWrap = document.getElementById("gate-checks");
    clearNode(checksWrap);
    const p99Ok = num(summary.p99_ms) <= num(gate.threshold_p99_ms);
    const errOk = num(summary.error_rate) <= num(gate.threshold_error_rate_max);
    const minQps = num(gate.threshold_min_qps);
    const qpsOk = minQps <= 0 || num(summary.qps) >= minQps;

    checksWrap.appendChild(el(
      "span",
      `pill ${p99Ok ? "pill-pass" : "pill-fail"} mono-value`,
      `P99 ${fmtFixed(summary.p99_ms, 2)} <= ${fmtFixed(gate.threshold_p99_ms, 2)} ms`
    ));
    checksWrap.appendChild(el(
      "span",
      `pill ${errOk ? "pill-pass" : "pill-fail"} mono-value`,
      `错误率 ${fmtPct(summary.error_rate)} <= ${fmtPct(gate.threshold_error_rate_max)}`
    ));
    if (minQps > 0) {
      checksWrap.appendChild(el(
        "span",
        `pill ${qpsOk ? "pill-pass" : "pill-fail"} mono-value`,
        `QPS ${fmtQps(summary.qps)} >= ${fmtQps(minQps)}`
      ));
    }

    const reasonsList = document.getElementById("gate-reasons");
    clearNode(reasonsList);
    const reasons = Array.isArray(gate.failure_reasons) ? gate.failure_reasons : [];
    if (reasons.length > 0) {
      reasonsList.classList.remove("hidden");
      for (const reason of reasons) {
        reasonsList.appendChild(el("li", "", translateReason(reason)));
      }
    } else {
      reasonsList.classList.add("hidden");
    }
  }

  function renderDeltaBadge(node, current, previous, higherIsBetter) {
    node.textContent = "";
    node.className = "kpi-delta";
    if (!Number.isFinite(previous) || previous <= 0) return;
    const pct = ((current - previous) / previous) * 100;
    if (Math.abs(pct) < 0.05) {
      node.textContent = "0.0%";
      node.classList.add("delta-flat");
      return;
    }
    const sign = pct > 0 ? "+" : "";
    node.textContent = `${sign}${pct.toFixed(1)}%`;
    const isGood = higherIsBetter ? pct > 0 : pct < 0;
    node.classList.add(isGood ? "delta-good" : "delta-bad");
  }

  function renderKpis(report, history) {
    const s = report.summary || {};
    const m = report.meta || {};
    const g = report.gate || {};

    let prev = null;
    if (history.length >= 2) {
      const last = history[history.length - 1];
      prev = last && last.run_id === m.run_id ? history[history.length - 2] : last;
    }

    const qpsEl = document.getElementById("kpi-qps");
    qpsEl.textContent = fmtQps(s.qps);
    qpsEl.className = "kpi-value mono-value tone-accent";
    document.getElementById("kpi-qps-sub").textContent = `总计 ${fmtInt(s.total_requests)} 次请求`;
    renderDeltaBadge(document.getElementById("kpi-qps-delta"), num(s.qps), prev ? num(prev.qps) : NaN, true);

    const p99El = document.getElementById("kpi-p99");
    p99El.textContent = fmtMs(s.p99_ms);
    const p99Exceeds = num(s.p99_ms) > num(g.threshold_p99_ms);
    p99El.className = `kpi-value mono-value ${p99Exceeds ? "tone-fail" : "tone-pass"}`;
    document.getElementById("kpi-p99-sub").textContent = `阈值 ${fmtFixed(g.threshold_p99_ms, 1)} ms • 均值 ${fmtMs(s.avg_ms)}`;
    renderDeltaBadge(document.getElementById("kpi-p99-delta"), num(s.p99_ms), prev ? num(prev.p99_ms) : NaN, false);

    document.getElementById("kpi-p95").textContent = fmtMs(s.p95_ms);
    document.getElementById("kpi-percentiles-sub").textContent = `P50 ${fmtMs(s.p50_ms)} • P99.9 ${fmtMs(s.p999_ms)}`;

    const errEl = document.getElementById("kpi-error-rate");
    errEl.textContent = fmtPct(s.error_rate);
    const errExceeds = num(s.error_rate) > num(g.threshold_error_rate_max);
    errEl.className = `kpi-value mono-value ${errExceeds ? "tone-fail" : "tone-pass"}`;
    document.getElementById("kpi-error-sub").textContent = `失败 ${fmtInt(s.failed_requests)} / 成功 ${fmtInt(s.success_requests)}`;

    document.getElementById("kpi-throughput").textContent = `${fmtFixed(s.throughput_mb_s, 2)} MB/s`;
    document.getElementById("kpi-throughput-sub").textContent = `最小 ${fmtMs(s.min_ms)} • 最大 ${fmtMs(s.max_ms)}`;

    const totalConnects = num(m.total_connects);
    const totalReqs = num(s.total_requests);
    const reuseEl = document.getElementById("kpi-reuse");
    if (totalConnects > 0) {
      const ratio = totalReqs / totalConnects;
      reuseEl.textContent = `${ratio >= 100 ? fmtInt(ratio) : ratio.toFixed(1)}x`;
      reuseEl.className = "kpi-value mono-value tone-pass";
      document.getElementById("kpi-reuse-sub").textContent = `共复用 ${fmtInt(totalConnects)} 条 TCP 长连接`;
    } else {
      reuseEl.textContent = "-";
      reuseEl.className = "kpi-value mono-value";
      document.getElementById("kpi-reuse-sub").textContent = "暂无建连统计";
    }
  }

  function renderScalingChart(report) {
    const wrap = document.getElementById("scaling-chart-wrap");
    const tableWrap = document.getElementById("scaling-table-wrap");
    const peakBadge = document.getElementById("scaling-peak-badge");
    clearNode(wrap);
    clearNode(tableWrap);

    const curve = Array.isArray(report.scaling_curve) ? report.scaling_curve : [];
    if (curve.length === 0) {
      peakBadge.classList.add("hidden");
      const m = report.meta || {};
      const s = report.summary || {};
      wrap.appendChild(el(
        "div",
        "placeholder-note",
        `当前为单并发档位运行（${fmtInt(m.connections)} 并发 -> ${fmtQps(s.qps)} QPS，P99 ${fmtMs(s.p99_ms)}）。执行 "pulsebench suite --self-server --scaling 4,16,32,64 --out-dir dashboard/data" 即可绘制完整多并发拐点曲线。`
      ));
      return;
    }

    let peakIdx = 0;
    for (let i = 1; i < curve.length; ++i) {
      if (num(curve[i].qps) > num(curve[peakIdx].qps)) peakIdx = i;
    }
    const peak = curve[peakIdx];
    peakBadge.classList.remove("hidden");
    peakBadge.textContent = `峰值: ${fmtQps(peak.qps)} QPS @ ${fmtInt(peak.connections)} 并发`;

    const W = 640;
    const H = 260;
    const padL = 62;
    const padR = 58;
    const padT = 22;
    const padB = 34;
    const plotW = W - padL - padR;
    const plotH = H - padT - padB;

    const maxQps = Math.max(1, ...curve.map((p) => num(p.qps))) * 1.15;
    const maxLat = Math.max(0.5, ...curve.map((p) => Math.max(num(p.p99_ms), num(p.p95_ms)))) * 1.2;

    const xAt = (i) => (curve.length === 1 ? padL + plotW / 2 : padL + (i / (curve.length - 1)) * plotW);
    const yQps = (v) => padT + plotH - (num(v) / maxQps) * plotH;
    const yLat = (v) => padT + plotH - (num(v) / maxLat) * plotH;

    const svg = svgEl("svg", { viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": "并发扩展拐点曲线图" });

    const defs = svgEl("defs");
    const grad = svgEl("linearGradient", { id: "qps-area-grad", x1: "0", y1: "0", x2: "0", y2: "1" });
    grad.appendChild(svgEl("stop", { offset: "0%", "stop-color": "var(--accent)", "stop-opacity": "0.28" }));
    grad.appendChild(svgEl("stop", { offset: "100%", "stop-color": "var(--accent)", "stop-opacity": "0.0" }));
    defs.appendChild(grad);
    svg.appendChild(defs);

    const ticks = 4;
    for (let t = 0; t <= ticks; ++t) {
      const ratio = t / ticks;
      const y = padT + plotH * (1 - ratio);
      svg.appendChild(svgEl("line", {
        x1: padL, y1: y, x2: W - padR, y2: y,
        stroke: "var(--grid-line)", "stroke-width": 1
      }));
      const leftLabel = svgEl("text", { x: padL - 8, y: y + 4, "text-anchor": "end", class: "svg-axis-label" });
      leftLabel.textContent = fmtQps(maxQps * ratio);
      svg.appendChild(leftLabel);

      const rightLabel = svgEl("text", { x: W - padR + 8, y: y + 4, "text-anchor": "start", class: "svg-axis-label" });
      rightLabel.textContent = `${(maxLat * ratio).toFixed(maxLat >= 20 ? 0 : 1)}ms`;
      svg.appendChild(rightLabel);
    }

    const qpsPts = curve.map((p, i) => `${xAt(i).toFixed(1)},${yQps(p.qps).toFixed(1)}`);
    if (curve.length > 1) {
      const areaPath = `M ${xAt(0).toFixed(1)} ${(padT + plotH).toFixed(1)} L ${qpsPts.join(" L ")} L ${xAt(curve.length - 1).toFixed(1)} ${(padT + plotH).toFixed(1)} Z`;
      svg.appendChild(svgEl("path", { d: areaPath, fill: "url(#qps-area-grad)" }));
      svg.appendChild(svgEl("polyline", {
        points: qpsPts.join(" "), fill: "none",
        stroke: "var(--accent)", "stroke-width": 2.6, "stroke-linejoin": "round", "stroke-linecap": "round"
      }));

      const p95Pts = curve.map((p, i) => `${xAt(i).toFixed(1)},${yLat(p.p95_ms).toFixed(1)}`).join(" ");
      svg.appendChild(svgEl("polyline", {
        points: p95Pts, fill: "none",
        stroke: "var(--purple)", "stroke-width": 1.8, "stroke-dasharray": "4 4", "stroke-linejoin": "round"
      }));

      const p99Pts = curve.map((p, i) => `${xAt(i).toFixed(1)},${yLat(p.p99_ms).toFixed(1)}`).join(" ");
      svg.appendChild(svgEl("polyline", {
        points: p99Pts, fill: "none",
        stroke: "var(--warn)", "stroke-width": 2.3, "stroke-linejoin": "round", "stroke-linecap": "round"
      }));
    }

    const peakX = xAt(peakIdx);
    svg.appendChild(svgEl("line", {
      x1: peakX, y1: padT, x2: peakX, y2: padT + plotH,
      stroke: "var(--accent)", "stroke-width": 1, "stroke-dasharray": "3 3", opacity: "0.45"
    }));

    curve.forEach((p, i) => {
      const cx = xAt(i);
      const qy = yQps(p.qps);
      const ly = yLat(p.p99_ms);

      const xText = svgEl("text", { x: cx, y: H - 10, "text-anchor": "middle", class: "svg-axis-label" });
      xText.textContent = `${fmtInt(p.connections)} 并发`;
      svg.appendChild(xText);

      svg.appendChild(svgEl("circle", {
        cx, cy: qy, r: i === peakIdx ? 5.5 : 4,
        fill: "var(--bg-elevated)", stroke: "var(--accent)", "stroke-width": 2.4
      }));
      svg.appendChild(svgEl("circle", {
        cx, cy: ly, r: 3.6,
        fill: "var(--bg-elevated)", stroke: "var(--warn)", "stroke-width": 2.2
      }));

      const hit = svgEl("rect", {
        x: cx - 22, y: padT, width: 44, height: plotH,
        fill: "transparent", class: "svg-interactive"
      });
      const rows = [
        ["吞吐量 QPS", fmtQps(p.qps)],
        ["P95 延迟", fmtMs(p.p95_ms)],
        ["P99 延迟", fmtMs(p.p99_ms)],
        ["错误率", fmtPct(p.error_rate)]
      ];
      hit.addEventListener("mouseenter", (e) => showTooltip(e, `${fmtInt(p.connections)} 并发连接`, rows));
      hit.addEventListener("mousemove", moveTooltip);
      hit.addEventListener("mouseleave", hideTooltip);
      svg.appendChild(hit);
    });

    wrap.appendChild(svg);

    const tbl = el("table", "data-table");
    const thead = el("thead");
    const hrow = el("tr");
    for (const [label, isNum] of [["并发连接数", true], ["QPS", true], ["P95 (ms)", true], ["P99 (ms)", true], ["错误率", true]]) {
      hrow.appendChild(el("th", isNum ? "num" : "", label));
    }
    thead.appendChild(hrow);
    tbl.appendChild(thead);

    const tbody = el("tbody");
    curve.forEach((p, idx) => {
      const tr = el("tr", idx === peakIdx ? "is-current" : "");
      tr.appendChild(el("td", "num", fmtInt(p.connections)));
      tr.appendChild(el("td", "num", fmtQps(p.qps)));
      tr.appendChild(el("td", "num", fmtFixed(p.p95_ms, 2)));
      tr.appendChild(el("td", "num", fmtFixed(p.p99_ms, 2)));
      tr.appendChild(el("td", "num", fmtPct(p.error_rate)));
      tbody.appendChild(tr);
    });
    tbl.appendChild(tbody);
    const scroller = el("div", "table-scroll");
    scroller.appendChild(tbl);
    tableWrap.appendChild(scroller);
  }

  function renderBucketsAndLadder(report) {
    const wrap = document.getElementById("buckets-chart-wrap");
    const ladder = document.getElementById("percentile-ladder");
    const badge = document.getElementById("bucket-conservation-badge");
    clearNode(wrap);
    clearNode(ladder);

    const rawBuckets = Array.isArray(report.latency_buckets) && report.latency_buckets.length > 0
      ? report.latency_buckets
      : DEFAULT_BUCKETS.map((label) => ({ label, count: 0 }));

    const totalSamples = rawBuckets.reduce((acc, b) => acc + num(b.count), 0);
    badge.textContent = `${fmtInt(totalSamples)} 条样本`;

    const W = 500;
    const H = 225;
    const padL = 52;
    const padR = 16;
    const padT = 24;
    const padB = 34;
    const plotW = W - padL - padR;
    const plotH = H - padT - padB;
    const maxCount = Math.max(1, ...rawBuckets.map((b) => num(b.count))) * 1.15;

    const svg = svgEl("svg", { viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": "延迟分布柱状图" });

    for (let t = 0; t <= 4; ++t) {
      const ratio = t / 4;
      const y = padT + plotH * (1 - ratio);
      svg.appendChild(svgEl("line", {
        x1: padL, y1: y, x2: W - padR, y2: y,
        stroke: "var(--grid-line)", "stroke-width": 1
      }));
      const lbl = svgEl("text", { x: padL - 8, y: y + 4, "text-anchor": "end", class: "svg-axis-label" });
      lbl.textContent = fmtInt(maxCount * ratio);
      svg.appendChild(lbl);
    }

    const barColors = ["var(--pass)", "var(--accent)", "var(--purple)", "var(--warn)", "var(--fail)"];
    const slotW = plotW / rawBuckets.length;
    const barW = Math.min(54, slotW * 0.56);

    rawBuckets.forEach((b, i) => {
      const count = num(b.count);
      const pct = totalSamples > 0 ? (count / totalSamples) * 100 : 0;
      const barH = (count / maxCount) * plotH;
      const x = padL + i * slotW + (slotW - barW) / 2;
      const y = padT + plotH - barH;
      const fill = barColors[i % barColors.length];

      const rect = svgEl("rect", {
        x, y, width: barW, height: Math.max(count > 0 ? 3 : 0, barH),
        rx: 6, fill, opacity: "0.88", class: "svg-interactive"
      });
      const labelText = str(b.label, DEFAULT_BUCKETS[i] || `B${i}`);
      const rows = [
        ["请求数", fmtInt(count)],
        ["占比", `${pct.toFixed(2)}%`]
      ];
      rect.addEventListener("mouseenter", (e) => showTooltip(e, `延迟区间 ${labelText}`, rows));
      rect.addEventListener("mousemove", moveTooltip);
      rect.addEventListener("mouseleave", hideTooltip);
      svg.appendChild(rect);

      const topLabel = svgEl("text", {
        x: x + barW / 2, y: Math.max(padT - 5, y - 6),
        "text-anchor": "middle", class: "svg-bar-label"
      });
      topLabel.textContent = pct >= 0.1 || count === 0 ? `${pct.toFixed(pct >= 10 ? 0 : 1)}%` : "<0.1%";
      svg.appendChild(topLabel);

      const xLabel = svgEl("text", {
        x: x + barW / 2, y: H - 10,
        "text-anchor": "middle", class: "svg-axis-label"
      });
      xLabel.textContent = labelText;
      svg.appendChild(xLabel);
    });

    wrap.appendChild(svg);

    const s = report.summary || {};
    const ladderItems = [
      ["最小", num(s.min_ms)],
      ["P50", num(s.p50_ms)],
      ["均值", num(s.avg_ms)],
      ["P90", num(s.p90_ms)],
      ["P95", num(s.p95_ms)],
      ["P99", num(s.p99_ms)],
      ["P99.9", num(s.p999_ms)],
      ["最大", num(s.max_ms)]
    ];
    const maxScale = Math.max(0.001, num(s.max_ms), num(s.p999_ms), num(s.p99_ms));
    for (const [label, value] of ladderItems) {
      const card = el("div", "ladder-item");
      const head = el("div", "ladder-head");
      head.appendChild(el("span", "", label));
      head.appendChild(el("strong", "", value >= 100 ? value.toFixed(1) : value.toFixed(2)));
      const track = el("div", "ladder-track");
      const fill = el("div", "ladder-fill");
      fill.style.width = `${Math.min(100, Math.max(value > 0 ? 4 : 0, (value / maxScale) * 100)).toFixed(1)}%`;
      if (label === "P99" || label === "P99.9") fill.style.background = "var(--warn)";
      if (label === "最大") fill.style.background = "var(--purple)";
      track.appendChild(fill);
      card.appendChild(head);
      card.appendChild(track);
      ladder.appendChild(card);
    }
  }

  function renderErrors(report) {
    const container = document.getElementById("error-breakdown");
    const badge = document.getElementById("error-total-badge");
    clearNode(container);

    const errs = report.errors || {};
    const entries = [
      ["建连失败（Connect）", num(errs.connect_errors)],
      ["请求超时（Timeout）", num(errs.timeouts)],
      ["客户端错误（HTTP 4xx）", num(errs.http_4xx)],
      ["服务端错误（HTTP 5xx）", num(errs.http_5xx)],
      ["协议异常（Protocol）", num(errs.protocol_errors)]
    ];
    const total = entries.reduce((acc, [, v]) => acc + v, 0);
    badge.textContent = `${fmtInt(total)} 次错误`;
    badge.className = total === 0 ? "pill pill-pass" : "pill pill-fail";

    const denom = Math.max(1, total);
    for (const [label, count] of entries) {
      const row = el("div", "error-row");
      const head = el("div", "error-row-head");
      head.appendChild(el("span", "", label));
      const share = total > 0 ? ` (${((count / total) * 100).toFixed(1)}%)` : "";
      head.appendChild(el("strong", "mono-value", `${fmtInt(count)}${share}`));
      const track = el("div", "error-track");
      const fill = el("div", "error-fill");
      fill.style.width = `${total > 0 ? (count / denom) * 100 : 0}%`;
      track.appendChild(fill);
      row.appendChild(head);
      row.appendChild(track);
      container.appendChild(row);
    }
  }

  function renderComparison(history) {
    const selA = document.getElementById("compare-select-a");
    const selB = document.getElementById("compare-select-b");
    const grid = document.getElementById("compare-grid");
    const controls = document.getElementById("compare-controls");
    clearNode(selA);
    clearNode(selB);
    clearNode(grid);

    if (history.length < 2) {
      controls.classList.add("hidden");
      grid.appendChild(el(
        "div",
        "placeholder-note",
        "同一输出目录累计至少 2 次真实压测后，即可在此自由对比任意两轮的吞吐与尾延迟变化。"
      ));
      return;
    }

    controls.classList.remove("hidden");
    const ordered = [...history].reverse();
    ordered.forEach((run, idx) => {
      const label = `${str(run.run_id)} [${formatMode(run.mode)}] ${fmtQps(run.qps)} QPS`;
      const optA = el("option", "", label);
      optA.value = String(idx);
      const optB = el("option", "", label);
      optB.value = String(idx);
      selA.appendChild(optA);
      selB.appendChild(optB);
    });

    selA.value = "1";
    selB.value = "0";

    const drawCompare = () => {
      clearNode(grid);
      const runA = ordered[Number(selA.value)] || ordered[1];
      const runB = ordered[Number(selB.value)] || ordered[0];
      const metrics = [
        ["吞吐量（QPS）", num(runA.qps), num(runB.qps), fmtQps, true],
        ["P99 尾延迟", num(runA.p99_ms), num(runB.p99_ms), fmtMs, false],
        ["P95 延迟", num(runA.p95_ms), num(runB.p95_ms), fmtMs, false],
        ["请求错误率", num(runA.error_rate), num(runB.error_rate), fmtPct, false]
      ];
      for (const [title, valA, valB, formatter, higherBetter] of metrics) {
        const tile = el("div", "compare-tile");
        tile.appendChild(el("div", "compare-tile-title", title));
        const row = el("div", "compare-tile-vals");
        row.appendChild(el("span", "", `${formatter(valA)} -> ${formatter(valB)}`));
        const deltaEl = el("span", "compare-tile-delta");
        if (valA === 0 && valB === 0) {
          deltaEl.textContent = "0.0%";
          deltaEl.classList.add("delta-flat");
        } else if (valA === 0) {
          deltaEl.textContent = valB > 0 ? "+∞" : "0.0%";
          deltaEl.classList.add(higherBetter ? "delta-good" : "delta-bad");
        } else {
          const pct = ((valB - valA) / valA) * 100;
          const sign = pct > 0 ? "+" : "";
          deltaEl.textContent = `${sign}${pct.toFixed(1)}%`;
          if (Math.abs(pct) < 0.05) deltaEl.classList.add("delta-flat");
          else deltaEl.classList.add((higherBetter ? pct > 0 : pct < 0) ? "delta-good" : "delta-bad");
        }
        row.appendChild(deltaEl);
        tile.appendChild(row);
        grid.appendChild(tile);
      }
    };

    selA.onchange = drawCompare;
    selB.onchange = drawCompare;
    drawCompare();
  }

  function renderHistory(history, report) {
    const countBadge = document.getElementById("history-count-badge");
    const trendWrap = document.getElementById("history-trend-wrap");
    const tbody = document.getElementById("history-tbody");
    clearNode(trendWrap);
    clearNode(tbody);

    countBadge.textContent = `${fmtInt(history.length)} 条记录`;

    if (history.length === 0) {
      trendWrap.appendChild(el("div", "placeholder-note", "history.json 中暂无历史记录。"));
      return;
    }

    const W = 1040;
    const H = 165;
    const padL = 62;
    const padR = 58;
    const padT = 18;
    const padB = 28;
    const plotW = W - padL - padR;
    const plotH = H - padT - padB;

    const maxQps = Math.max(1, ...history.map((r) => num(r.qps))) * 1.15;
    const maxP99 = Math.max(0.5, ...history.map((r) => num(r.p99_ms))) * 1.2;
    const xAt = (i) => (history.length === 1 ? padL + plotW / 2 : padL + (i / (history.length - 1)) * plotW);
    const yQps = (v) => padT + plotH - (num(v) / maxQps) * plotH;
    const yP99 = (v) => padT + plotH - (num(v) / maxP99) * plotH;

    const svg = svgEl("svg", { viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": "历史 QPS 与 P99 趋势图" });
    for (let t = 0; t <= 3; ++t) {
      const ratio = t / 3;
      const y = padT + plotH * (1 - ratio);
      svg.appendChild(svgEl("line", { x1: padL, y1: y, x2: W - padR, y2: y, stroke: "var(--grid-line)", "stroke-width": 1 }));
      const leftLbl = svgEl("text", { x: padL - 8, y: y + 4, "text-anchor": "end", class: "svg-axis-label" });
      leftLbl.textContent = fmtQps(maxQps * ratio);
      svg.appendChild(leftLbl);
      const rightLbl = svgEl("text", { x: W - padR + 8, y: y + 4, "text-anchor": "start", class: "svg-axis-label" });
      rightLbl.textContent = `${(maxP99 * ratio).toFixed(maxP99 >= 20 ? 0 : 1)}ms`;
      svg.appendChild(rightLbl);
    }

    if (history.length > 1) {
      svg.appendChild(svgEl("polyline", {
        points: history.map((r, i) => `${xAt(i).toFixed(1)},${yQps(r.qps).toFixed(1)}`).join(" "),
        fill: "none", stroke: "var(--accent)", "stroke-width": 2.3, "stroke-linejoin": "round"
      }));
      svg.appendChild(svgEl("polyline", {
        points: history.map((r, i) => `${xAt(i).toFixed(1)},${yP99(r.p99_ms).toFixed(1)}`).join(" "),
        fill: "none", stroke: "var(--warn)", "stroke-width": 2.0, "stroke-dasharray": "5 3", "stroke-linejoin": "round"
      }));
    }

    history.forEach((run, i) => {
      const cx = xAt(i);
      const qy = yQps(run.qps);
      const py = yP99(run.p99_ms);
      svg.appendChild(svgEl("circle", {
        cx, cy: qy, r: 4,
        fill: run.gate_passed ? "var(--pass)" : "var(--fail)",
        stroke: "var(--bg-elevated)", "stroke-width": 1.6
      }));
      svg.appendChild(svgEl("circle", {
        cx, cy: py, r: 3.2,
        fill: "var(--bg-elevated)", stroke: "var(--warn)", "stroke-width": 1.8
      }));
      const hit = svgEl("rect", {
        x: cx - 16, y: padT, width: 32, height: plotH,
        fill: "transparent", class: "svg-interactive"
      });
      const rows = [
        ["压测模式", formatMode(run.mode)],
        ["吞吐量 QPS", fmtQps(run.qps)],
        ["P99 尾延迟", fmtMs(run.p99_ms)],
        ["错误率", fmtPct(run.error_rate)],
        ["门禁状态", run.gate_passed ? "通过" : "未通过"]
      ];
      hit.addEventListener("mouseenter", (e) => showTooltip(e, str(run.run_id), rows));
      hit.addEventListener("mousemove", moveTooltip);
      hit.addEventListener("mouseleave", hideTooltip);
      svg.appendChild(hit);
    });
    trendWrap.appendChild(svg);

    const currentId = report && report.meta ? report.meta.run_id : "";
    let highlightedCurrent = false;
    for (const run of [...history].reverse()) {
      const isCurrent = !highlightedCurrent && currentId.length > 0 && run.run_id === currentId;
      if (isCurrent) highlightedCurrent = true;
      const tr = el("tr", isCurrent ? "is-current" : "");
      tr.appendChild(el("td", "mono-value", str(run.run_id)));
      tr.appendChild(el("td", "", formatMode(run.mode)));
      tr.appendChild(el("td", "", str(run.engine)));
      tr.appendChild(el("td", "mono-value", `${str(run.method, "GET").toUpperCase()} ${str(run.target_url)}`));
      tr.appendChild(el("td", "num", fmtInt(run.connections)));
      tr.appendChild(el("td", "num", fmtInt(run.total_requests)));
      tr.appendChild(el("td", "num", fmtQps(run.qps)));
      tr.appendChild(el("td", "num", fmtFixed(run.p95_ms, 2)));
      tr.appendChild(el("td", "num", fmtFixed(run.p99_ms, 2)));
      tr.appendChild(el("td", "num", fmtPct(run.error_rate)));
      const gateTd = el("td");
      gateTd.appendChild(el("span", run.gate_passed ? "pill pill-pass" : "pill pill-fail", run.gate_passed ? "通过" : "未通过"));
      tr.appendChild(gateTd);
      tbody.appendChild(tr);
    }
  }

  initTheme();
  setupFileLoader();
  loadInitialData();
})();
