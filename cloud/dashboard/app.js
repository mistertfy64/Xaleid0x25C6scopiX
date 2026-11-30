const siteHeader = document.querySelector("#site-header");
const secureLabel = document.querySelector(".secure-label");
const loginView = document.querySelector("#login-view");
const dashboardView = document.querySelector("#dashboard-view");
const dashboardActions = document.querySelector(".dashboard-actions");
const demoNotice = document.querySelector("#demo-notice");
const loginForm = document.querySelector("#login-form");
const loginButton = document.querySelector("#login-button");
const loginMessage = document.querySelector("#login-message");
const dashboardMessage = document.querySelector("#dashboard-message");
const emptyState = document.querySelector("#empty-state");
const historyTableWrap = document.querySelector("#history-table-wrap");
const historyBody = document.querySelector("#history-body");
const nodeFilterWrap = document.querySelector("#node-filter-wrap");
const nodeFilter = document.querySelector("#node-filter");
const refreshIntervalWrap = document.querySelector("#refresh-interval-wrap");
const refreshIntervalSelect = document.querySelector("#refresh-interval");
const refreshButton = document.querySelector("#refresh-button");
const logoutButton = document.querySelector("#logout-button");
const exportCsvButton = document.querySelector("#export-csv-button");
const liveStatus = document.querySelector("#live-status");
const liveStatusText = document.querySelector("#live-status-text");
const fingerStatus = document.querySelector("#finger-status");
const fingerStatusText = document.querySelector("#finger-status-text");
const alertBanner = document.querySelector("#alert-banner");
const aiAnalyzeButton = document.querySelector("#ai-analyze-button");
const aiRiskBadge = document.querySelector("#ai-risk-badge");
const aiSourceBadge = document.querySelector("#ai-source-badge");
const aiTrends = document.querySelector("#ai-trends");
const aiSummaryPanel = document.querySelector("#ai-summary-panel");
const aiHeadline = document.querySelector("#ai-headline");
const aiSummary = document.querySelector("#ai-summary");
const aiFindings = document.querySelector("#ai-findings");
const aiDisclaimer = document.querySelector("#ai-disclaimer");
const trendMetric = document.querySelector("#trend-metric");
const trendRange = document.querySelector("#trend-range");
const trendChart = document.querySelector("#trend-chart");
const chartWrap = document.querySelector(".chart-wrap");
const chartGrid = document.querySelector("#chart-grid");
const trendArea = document.querySelector("#trend-area");
const trendLine = document.querySelector("#trend-line");
const trendPoints = document.querySelector("#trend-points");
const trendEmpty = document.querySelector("#trend-empty");
const trendSummary = document.querySelector("#trend-summary");
const trendCount = document.querySelector("#trend-count");
const trendLatest = document.querySelector("#trend-latest");
const trendLatestTime = document.querySelector("#trend-latest-time");
const trendStats = document.querySelector("#trend-stats");
const trendTooltip = document.querySelector("#trend-tooltip");
const trendTooltipDate = document.querySelector("#trend-tooltip-date");
const trendTooltipValue = document.querySelector("#trend-tooltip-value");
const trendChartTitle = document.querySelector("#trend-chart-title");
const trendChartDescription = document.querySelector("#trend-chart-description");
const trendMetrics = {
  hr: { label: "ชีพจร", unit: "bpm", digits: 0, normalMin: 60, normalMax: 100 },
  spo2: { label: "SpO₂", unit: "%", digits: 0, normalMin: 95, normalMax: 100 },
  body_temp: { label: "อุณหภูมิร่างกาย", unit: "°C", digits: 1, normalMin: 36.0, normalMax: 37.5 },
  machine_temp: { label: "อุณหภูมิเครื่อง", unit: "°C", digits: 1, normalMin: 15.0, normalMax: 45.0 },
};
const metricCardConfig = [
  { key: "hr", cardId: "#card-hr", badgeId: "#badge-hr", valueId: "#heart-rate", unit: "bpm", digits: 0 },
  { key: "spo2", cardId: "#card-spo2", badgeId: "#badge-spo2", valueId: "#spo2", unit: "%", digits: 0 },
  { key: "body_temp", cardId: "#card-body-temp", badgeId: "#badge-body-temp", valueId: "#body-temp", unit: "°C", digits: 1 },
  { key: "machine_temp", cardId: "#card-machine-temp", badgeId: "#badge-machine-temp", valueId: "#machine-temp", unit: "°C", digits: 1 },
];
let viewerSession = null;
let refreshTimer = null;
let allReadings = [];
let currentReadings = [];

function setMessage(element, message, success = false) {
  element.textContent = message;
  element.classList.toggle("success", success);
}

function getApiUrl() {
  const url = new URL(document.querySelector("#api-url").value.trim());
  if (url.protocol !== "https:" || !url.hostname || url.username || url.password) {
    throw new Error("กรุณากรอก URL ของ API ที่ถูกต้องและใช้ HTTPS โดยไม่ฝังข้อมูลรับรองไว้ใน URL");
  }
  return url.href.replace(/\/+$/, "");
}

async function readJson(response) {
  try {
    return await response.json();
  } catch {
    return {};
  }
}

loginForm.addEventListener("submit", async (event) => {
  event.preventDefault();
  setMessage(loginMessage, "");
  loginButton.disabled = true;
  try {
    const apiUrl = getApiUrl();
    const response = await fetch(`${apiUrl}/login`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        username: document.querySelector("#username").value,
        password: document.querySelector("#password").value,
        client: "viewer",
      }),
    });
    const result = await readJson(response);
    if (response.status === 429) {
      throw new Error("พยายามเข้าสู่ระบบมากเกินไป กรุณารอหนึ่งนาทีแล้วลองอีกครั้ง");
    }
    if (!response.ok || !result.success) {
      throw new Error("เข้าสู่ระบบไม่สำเร็จ กรุณาตรวจสอบ URL และบัญชีผู้ดูแล");
    }
    viewerSession = { apiUrl, token: result.token, userID: result.userID };
    document.querySelector("#password").value = "";
    document.querySelector("#identity").textContent = `บัญชีผู้ดูแล · ผู้ใช้ ${result.userID}`;
    loginView.classList.add("hidden");
    siteHeader.classList.remove("hidden");
    dashboardView.classList.remove("hidden");
    await refreshReadings();
    if (viewerSession) {
      restartRefreshTimer();
    }
  } catch (error) {
    setMessage(loginMessage, error instanceof TypeError
      ? "เชื่อมต่อไม่ได้ กรุณาตรวจสอบ URL แบบ HTTPS เครือข่าย และการตั้งค่า CORS"
      : error.message);
  } finally {
    loginButton.disabled = false;
  }
});

function formatValue(value, unit, digits = 0) {
  if (value === null || value === undefined || value === "" || !Number.isFinite(Number(value))) {
    return "—";
  }
  const formatted = Number(value).toFixed(digits);
  return unit === "%" ? `${formatted}%` : `${formatted} ${unit}`;
}

function toMilliseconds(value) {
  const numeric = Number(value);
  if (Number.isFinite(numeric)) {
    return numeric < 1e12 ? numeric * 1000 : numeric;
  }
  const parsed = Date.parse(value);
  return Number.isFinite(parsed) ? parsed : 0;
}

function formatTime(value) {
  const milliseconds = toMilliseconds(value);
  if (!milliseconds) return "—";
  return new Intl.DateTimeFormat("th-TH", {
    dateStyle: "medium",
    timeStyle: "short",
  }).format(new Date(milliseconds));
}

function flattenReadings(records) {
  return records.flatMap((record) => {
    const items = Array.isArray(record.data) ? record.data : [record.data];
    return items
      .filter((item) => item && typeof item === "object")
      .map((item) => ({ ...item, t: item.t ?? record.timestamp }));
  }).sort((left, right) => toMilliseconds(right.t) - toMilliseconds(left.t));
}

function addCell(row, value) {
  const cell = document.createElement("td");
  cell.textContent = value;
  row.append(cell);
}

function updateNodeOptions(readings) {
  const nodeIds = [...new Set(
    readings
      .map((reading) => (typeof reading.node_id === "string" ? reading.node_id.trim() : ""))
      .filter(Boolean),
  )].sort();
  const previous = nodeFilter.value || "all";
  nodeFilter.replaceChildren();
  const allOption = document.createElement("option");
  allOption.value = "all";
  allOption.textContent = "ทุกโหนด";
  nodeFilter.append(allOption);
  for (const nodeId of nodeIds) {
    const option = document.createElement("option");
    option.value = nodeId;
    option.textContent = nodeId;
    nodeFilter.append(option);
  }
  nodeFilter.value = nodeIds.includes(previous) ? previous : "all";
  nodeFilterWrap.classList.toggle("hidden", nodeIds.length === 0);
}

function restartRefreshTimer() {
  if (refreshTimer) window.clearInterval(refreshTimer);
  refreshTimer = null;
  if (!viewerSession) return;
  const ms = Number(refreshIntervalSelect.value);
  if (Number.isFinite(ms) && ms > 0) {
    refreshTimer = window.setInterval(refreshReadings, ms);
  }
}

function evaluateVital(key, rawValue) {
  if (rawValue === null || rawValue === undefined || rawValue === "" || !Number.isFinite(Number(rawValue))) {
    return { level: "none", label: "รอข้อมูล" };
  }
  const value = Number(rawValue);
  if (key === "hr") {
    if (value < 50 || value > 115) return { level: "alert", label: "ผิดปกติ" };
    if (value < 60 || value > 100) return { level: "warn", label: "เฝ้าระวัง" };
    return { level: "ok", label: "ปกติ" };
  }
  if (key === "spo2") {
    if (value < 90) return { level: "alert", label: "ผิดปกติ" };
    if (value < 95) return { level: "warn", label: "เฝ้าระวัง" };
    return { level: "ok", label: "ปกติ" };
  }
  if (key === "body_temp") {
    if (value < 35.0 || value >= 38.5) return { level: "alert", label: "ผิดปกติ" };
    if (value < 36.0 || value > 37.5) return { level: "warn", label: "เฝ้าระวัง" };
    return { level: "ok", label: "ปกติ" };
  }
  if (key === "machine_temp") {
    if (value > 55.0) return { level: "alert", label: "ผิดปกติ" };
    if (value > 45.0) return { level: "warn", label: "เฝ้าระวัง" };
    return { level: "ok", label: "ปกติ" };
  }
  return { level: "none", label: "รอข้อมูล" };
}

function setPillState(element, level) {
  element.classList.remove("is-ok", "is-warn", "is-alert");
  if (level === "ok") element.classList.add("is-ok");
  else if (level === "warn") element.classList.add("is-warn");
  else if (level === "alert") element.classList.add("is-alert");
}

function updateSensorStrip(latest) {
  if (!latest) {
    setPillState(liveStatus, "none");
    liveStatusText.textContent = "รอข้อมูลจากโหนด";
    fingerStatus.classList.add("hidden");
    return;
  }
  const latestMs = toMilliseconds(latest.t);
  const ageSeconds = latestMs ? Math.max(0, Math.round((Date.now() - latestMs) / 1000)) : Infinity;
  const nodeLabel = latest.node_id ? ` (${latest.node_id})` : "";
  if (ageSeconds <= 60) {
    setPillState(liveStatus, "ok");
    liveStatusText.textContent = ageSeconds <= 5
      ? `ออนไลน์${nodeLabel} · อัปเดตเมื่อสักครู่`
      : `ออนไลน์${nodeLabel} · ${ageSeconds} วินาทีที่แล้ว`;
  } else {
    setPillState(liveStatus, "warn");
    const ageMin = Math.round(ageSeconds / 60);
    liveStatusText.textContent = `ออฟไลน์${nodeLabel} · ล่าสุด ${ageMin} นาทีที่แล้ว`;
  }

  if (typeof latest.finger === "boolean") {
    fingerStatus.classList.remove("hidden");
    setPillState(fingerStatus, latest.finger ? "ok" : "warn");
    fingerStatusText.textContent = latest.finger ? "เซ็นเซอร์: วางนิ้วอยู่" : "เซ็นเซอร์: รอวางนิ้ว";
  } else {
    fingerStatus.classList.add("hidden");
  }
}

function applyNodeFilterAndRender() {
  const selectedNode = nodeFilter.value || "all";
  const readings = selectedNode === "all"
    ? allReadings
    : allReadings.filter((reading) => reading.node_id === selectedNode);
  currentReadings = readings;
  const latest = readings[0];

  const alerts = [];
  let hasCritical = false;
  for (const config of metricCardConfig) {
    const raw = latest ? latest[config.key] : null;
    const status = evaluateVital(config.key, raw);
    const card = document.querySelector(config.cardId);
    const badge = document.querySelector(config.badgeId);
    document.querySelector(config.valueId).textContent = latest
      ? formatValue(raw, config.unit, config.digits)
      : "—";
    setPillState(card, status.level);
    setPillState(badge, status.level);
    badge.textContent = status.label;
    if (status.level === "warn" || status.level === "alert") {
      if (status.level === "alert") hasCritical = true;
      alerts.push(`${trendMetrics[config.key].label} (${formatValue(raw, config.unit, config.digits)} · ${status.label})`);
    }
  }

  updateSensorStrip(latest);
  if (alerts.length > 0) {
    alertBanner.classList.remove("hidden");
    alertBanner.classList.toggle("is-alert", hasCritical);
    const prefix = hasCritical ? "แจ้งเตือนค่าผิดปกติ:" : "ควรเฝ้าระวัง:";
    alertBanner.textContent = `${prefix} ${alerts.join(" · ")}`;
  } else {
    alertBanner.classList.add("hidden");
    alertBanner.classList.remove("is-alert");
    alertBanner.textContent = "";
  }

  historyBody.replaceChildren();
  const recent = readings.slice(0, 12);
  historyTableWrap.classList.toggle("hidden", recent.length === 0);
  exportCsvButton.classList.toggle("hidden", readings.length === 0);
  emptyState.classList.toggle("hidden", recent.length > 0);
  emptyState.textContent = recent.length ? "" : "ยังไม่มีข้อมูลการวัด";
  for (const reading of recent) {
    const row = document.createElement("tr");
    addCell(row, formatTime(reading.t));
    addCell(row, reading.node_id || "—");
    addCell(row, formatValue(reading.hr, "bpm"));
    addCell(row, formatValue(reading.spo2, "%"));
    addCell(row, formatValue(reading.body_temp, "°C", 1));
    addCell(row, formatValue(reading.machine_temp, "°C", 1));
    historyBody.append(row);
  }
  renderAiAnalysis(computeLocalAnalysis(readings));
  renderTrend();
}

function computeLocalAnalysis(readings) {
  const disclaimer = "การวิเคราะห์นี้เป็นข้อมูลเบื้องต้นเพื่อช่วยเฝ้าระวังเท่านั้น ไม่ใช่การวินิจฉัยทางการแพทย์";
  if (!readings || readings.length === 0) {
    return {
      source: "local",
      risk_score: 0,
      risk_level: "unknown",
      risk_label: "รอข้อมูล",
      findings: [],
      summary: "ยังไม่มีข้อมูลสัญญาณชีพสำหรับวิเคราะห์ กรุณารอข้อมูลจากโหนดเซ็นเซอร์",
      disclaimer,
    };
  }
  const ordered = [...readings].sort((a, b) => toMilliseconds(a.t) - toMilliseconds(b.t));
  const nums = (key) => ordered
    .map((item) => item[key])
    .filter((v) => v !== null && v !== undefined && v !== "" && Number.isFinite(Number(v)))
    .map(Number);
  const hrVals = nums("hr");
  const spo2Vals = nums("spo2");
  const tempVals = nums("body_temp");
  const machVals = nums("machine_temp");
  const latestHr = hrVals.at(-1);
  const latestSpo2 = spo2Vals.at(-1);
  const latestTemp = tempVals.at(-1);
  const latestMach = machVals.at(-1);

  const scoreHr = (v) => (v === undefined ? 0 : (v <= 40 || v >= 131) ? 3 : v >= 111 ? 2 : (v <= 50 || v >= 91) ? 1 : 0);
  const scoreSpo2 = (v) => (v === undefined ? 0 : v <= 91 ? 3 : v <= 93 ? 2 : v <= 95 ? 1 : 0);
  const scoreTemp = (v) => (v === undefined ? 0 : (v <= 35.0 || v >= 39.1) ? 3 : v >= 38.1 ? 2 : (v <= 36.0 || v >= 37.6) ? 1 : 0);
  const sHr = scoreHr(latestHr);
  const sSp = scoreSpo2(latestSpo2);
  const sTp = scoreTemp(latestTemp);
  const riskScore = sHr + sSp + sTp;
  const maxSingle = Math.max(sHr, sSp, sTp);
  const riskLevel = (riskScore >= 5 || maxSingle >= 3) ? "high" : riskScore >= 2 ? "moderate" : "low";
  const riskLabel = riskLevel === "high" ? "ความเสี่ยงสูง" : riskLevel === "moderate" ? "ควรเฝ้าระวัง" : "ความเสี่ยงต่ำ";

  const trendOf = (vals, delta) => {
    if (vals.length < 4) return "stable";
    const mid = Math.floor(vals.length / 2);
    const early = vals.slice(0, mid).reduce((a, b) => a + b, 0) / mid;
    const late = vals.slice(mid).reduce((a, b) => a + b, 0) / (vals.length - mid);
    return late - early >= delta ? "rising" : late - early <= -delta ? "falling" : "stable";
  };

  const hrTrend = trendOf(hrVals, 5);
  const spo2Trend = trendOf(spo2Vals, 1.5);
  const tempTrend = trendOf(tempVals, 0.3);

  const findings = [];
  if (latestHr !== undefined) {
    if (latestHr > 100) findings.push(`ชีพจรล่าสุดสูงกว่าเกณฑ์ปกติ (${latestHr.toFixed(0)} bpm)`);
    else if (latestHr < 60) findings.push(`ชีพจรล่าสุดต่ำกว่าเกณฑ์ปกติ (${latestHr.toFixed(0)} bpm)`);
    if (hrTrend === "rising") findings.push("แนวโน้มชีพจรมีทิศทางเพิ่มขึ้นต่อเนื่อง");
    else if (hrTrend === "falling") findings.push("แนวโน้มชีพจรมีทิศทางลดลง");
  }
  if (latestSpo2 !== undefined) {
    if (latestSpo2 < 95) findings.push(`ค่า SpO₂ ล่าสุดต่ำกว่าเกณฑ์ปกติ (${latestSpo2.toFixed(0)}%) ควรตรวจสอบการวางนิ้วและวัดซ้ำ`);
    if (spo2Trend === "falling") findings.push("แนวโน้มค่า SpO₂ ลดลง ควรเฝ้าระวังอย่างใกล้ชิด");
  }
  if (latestTemp !== undefined) {
    if (latestTemp > 37.5) findings.push(`อุณหภูมิร่างกายล่าสุดสูงกว่าปกติ (${latestTemp.toFixed(1)} °C)`);
    else if (latestTemp < 36.0) findings.push(`อุณหภูมิร่างกายล่าสุดค่อนข้างต่ำ (${latestTemp.toFixed(1)} °C)`);
  }
  if (latestMach !== undefined && latestMach > 45.0) {
    findings.push(`อุณหภูมิเครื่องค่อนข้างสูง (${latestMach.toFixed(1)} °C)`);
  }
  const hasTrendWarning = hrTrend === "rising" || spo2Trend === "falling" || tempTrend === "rising";
  if (findings.length === 0) {
    findings.push("สัญญาณชีพหลักทั้งหมดอยู่ในเกณฑ์ปกติและมีแนวโน้มคงที่");
  }

  const summary = riskLevel === "high"
    ? `คะแนนเฝ้าระวัง ${riskScore} (${riskLabel}) — พบค่าผิดปกติสำคัญ แนะนำให้วัดซ้ำทันทีและปรึกษาบุคลากรทางการแพทย์หากค่าผิดปกติต่อเนื่อง`
    : riskLevel === "moderate"
      ? `คะแนนเฝ้าระวัง ${riskScore} (${riskLabel}) — พบค่าบางรายการออกนอกเกณฑ์ แนะนำให้นั่งพัก 2–3 นาทีแล้ววัดซ้ำเพื่อติดตามแนวโน้ม`
      : hasTrendWarning
        ? `คะแนนเฝ้าระวัง ${riskScore} (${riskLabel}) — ค่าล่าสุดยังอยู่ในเกณฑ์ปกติ แต่มีแนวโน้มเปลี่ยนแปลง ควรติดตามต่อเนื่อง`
        : `คะแนนเฝ้าระวัง ${riskScore} (${riskLabel}) — สัญญาณชีพทั้งหมดอยู่ในเกณฑ์ปกติและคงที่ สามารถติดตามตามรอบปกติได้`;

  return {
    source: "rule-based",
    risk_score: riskScore,
    risk_level: riskLevel,
    risk_label: riskLabel,
    stats: {
      hr: hrVals.length ? { trend: hrTrend, latest: latestHr } : null,
      spo2: spo2Vals.length ? { trend: spo2Trend, latest: latestSpo2 } : null,
      body_temp: tempVals.length ? { trend: tempTrend, latest: latestTemp } : null,
    },
    findings,
    summary,
    disclaimer,
  };
}

function renderAiTrends(stats) {
  aiTrends.replaceChildren();
  if (!stats || typeof stats !== "object") {
    aiTrends.classList.add("hidden");
    return;
  }
  const configs = [
    { key: "hr", label: "ชีพจร", warnOn: ["rising"] },
    { key: "spo2", label: "SpO₂", warnOn: ["falling"] },
    { key: "body_temp", label: "อุณหภูมิร่างกาย", warnOn: ["rising"] },
  ];
  const trendMeta = {
    rising: { arrow: "↗", text: "เพิ่มขึ้น" },
    falling: { arrow: "↘", text: "ลดลง" },
    stable: { arrow: "→", text: "คงที่" },
  };
  let count = 0;
  for (const cfg of configs) {
    const entry = stats[cfg.key];
    if (!entry || !entry.trend) continue;
    const meta = trendMeta[entry.trend] || trendMeta.stable;
    const chip = document.createElement("span");
    const isWarn = cfg.warnOn.includes(entry.trend);
    chip.className = `ai-trend-chip ${isWarn ? "is-warn" : "is-ok"}`;
    chip.textContent = `${cfg.label}: ${meta.arrow} ${meta.text}`;
    aiTrends.append(chip);
    count += 1;
  }
  aiTrends.classList.toggle("hidden", count === 0);
}

function renderAiAnalysis(result) {
  const levelMap = { low: "ok", moderate: "warn", high: "alert" };
  const pillLevel = levelMap[result.risk_level] || "none";
  setPillState(aiRiskBadge, pillLevel);
  setPillState(aiSummaryPanel, pillLevel);
  aiRiskBadge.textContent = result.risk_level === "unknown"
    ? "รอข้อมูล"
    : `${result.risk_label} (คะแนน ${result.risk_score})`;

  if (result.source === "gemini") {
    aiSourceBadge.textContent = "Gemini AI";
    aiSourceBadge.classList.remove("hidden");
  } else if (result.source === "demo-ai") {
    const nowText = new Intl.DateTimeFormat("th-TH", { timeStyle: "medium" }).format(new Date());
    aiSourceBadge.textContent = `AI จำลอง · ${nowText}`;
    aiSourceBadge.classList.remove("hidden");
  } else if (result.source === "rule-based") {
    aiSourceBadge.textContent = "วิเคราะห์อัตโนมัติ (ออฟไลน์)";
    aiSourceBadge.classList.remove("hidden");
  } else {
    aiSourceBadge.classList.add("hidden");
  }

  renderAiTrends(result.stats);
  const hasWarningTrend = result.stats?.hr?.trend === "rising"
    || result.stats?.spo2?.trend === "falling"
    || result.stats?.body_temp?.trend === "rising";
  const headline = result.risk_level === "high"
    ? "ความเสี่ยงสูง — ควรวัดซ้ำและปรึกษาแพทย์"
    : result.risk_level === "moderate"
      ? "ควรเฝ้าระวัง — พบค่าสัญญาณชีพออกนอกเกณฑ์"
      : result.risk_level === "low"
        ? (hasWarningTrend ? "ค่าล่าสุดปกติ — แต่พบแนวโน้มเปลี่ยนแปลง" : "สัญญาณชีพปกติและคงที่")
        : "รอข้อมูลสำหรับวิเคราะห์";
  aiHeadline.textContent = headline;
  aiSummary.textContent = result.summary || "—";
  aiFindings.replaceChildren();
  const items = Array.isArray(result.findings) && result.findings.length
    ? result.findings
    : ["ยังไม่มีประเด็นผิดปกติ"];
  for (const item of items) {
    const li = document.createElement("li");
    li.textContent = item;
    aiFindings.append(li);
  }
  if (result.disclaimer) aiDisclaimer.textContent = result.disclaimer;
}

function buildDemoAiResult(readings) {
  const base = computeLocalAnalysis(readings);
  const selected = nodeFilter.value || "all";
  const target = selected === "all" ? "ทุกโหนด" : selected;
  let summary = base.summary;
  if (base.risk_level === "high" || base.risk_level === "moderate") {
    summary = `(${target}) พบชีพจรและอุณหภูมิร่างกายสูงขึ้นร่วมกับค่า SpO₂ ลดลง (คะแนนเฝ้าระวัง ${base.risk_score}) แนะนำให้นั่งพัก 2–3 นาที ตรวจสอบการวางนิ้วแล้ววัดซ้ำ หากยังผิดปกติควรปรึกษาแพทย์`;
  } else if (base.risk_level === "low") {
    const hasWarningTrend = base.stats?.hr?.trend === "rising" || base.stats?.spo2?.trend === "falling";
    summary = hasWarningTrend
      ? `(${target}) ค่าล่าสุดยังอยู่ในเกณฑ์ปกติ แต่เมื่อรวมข้อมูล ${readings.length} จุดพบการเปลี่ยนแปลงแนวโน้ม แนะนำให้ลองเลือกดูแยกแต่ละโหนดเพื่อติดตามอย่างละเอียด`
      : `(${target}) จากข้อมูลล่าสุด ${readings.length} จุด ชีพจร SpO₂ และอุณหภูมิร่างกายอยู่ในเกณฑ์ปกติและมีเสถียรภาพดี สามารถติดตามต่อเนื่องตามรอบปกติได้`;
  }
  return { ...base, source: "demo-ai", summary };
}

async function runAiAnalysis() {
  aiAnalyzeButton.disabled = true;
  aiAnalyzeButton.textContent = "กำลังวิเคราะห์…";
  aiSummary.textContent = "กำลังวิเคราะห์ข้อมูลสัญญาณชีพ…";
  if (!viewerSession) {
    await new Promise((resolve) => window.setTimeout(resolve, 450));
    renderAiAnalysis(buildDemoAiResult(currentReadings));
    aiAnalyzeButton.disabled = false;
    aiAnalyzeButton.textContent = "วิเคราะห์ด้วย AI";
    return;
  }
  try {
    const response = await fetch(`${viewerSession.apiUrl}/analyze`, {
      method: "POST",
      headers: {
        "Content-Type": "application/json",
        Authorization: `Bearer ${viewerSession.token}`,
      },
      body: JSON.stringify({
        userID: viewerSession.userID,
        node_id: nodeFilter.value || "all",
        limit: 100,
      }),
    });
    const result = await readJson(response);
    if (response.status === 401) {
      signOut("เซสชันผู้ดูแลหมดอายุ กรุณาเข้าสู่ระบบอีกครั้ง");
      return;
    }
    if (!response.ok || !result.success) {
      throw new Error("วิเคราะห์ไม่สำเร็จ");
    }
    renderAiAnalysis(result);
  } catch {
    renderAiAnalysis(computeLocalAnalysis(currentReadings));
  } finally {
    aiAnalyzeButton.disabled = false;
    aiAnalyzeButton.textContent = "วิเคราะห์ด้วย AI";
  }
}

function renderReadings(records) {
  allReadings = flattenReadings(records);
  updateNodeOptions(allReadings);
  applyNodeFilterAndRender();
  document.querySelector("#updated-at").textContent =
    `อัปเดตแล้ว ${new Intl.DateTimeFormat("th-TH", { timeStyle: "short" }).format(new Date())}`;
}

function createSvgElement(name, attributes = {}, text = "") {
  const element = document.createElementNS("http://www.w3.org/2000/svg", name);
  for (const [key, value] of Object.entries(attributes)) {
    element.setAttribute(key, String(value));
  }
  element.textContent = text;
  return element;
}

function hideTrendTooltip() {
  trendTooltip.classList.remove("is-visible");
  trendTooltip.setAttribute("aria-hidden", "true");
}

function showTrendTooltip(reading, point, metric) {
  trendTooltipDate.textContent = formatTime(reading.time);
  trendTooltipValue.textContent = formatValue(reading.value, metric.unit, metric.digits);
  trendTooltip.classList.add("is-visible");
  trendTooltip.setAttribute("aria-hidden", "false");

  const wrapper = chartWrap.getBoundingClientRect();
  const marker = point.getBoundingClientRect();
  const tooltipWidth = trendTooltip.offsetWidth;
  const tooltipHeight = trendTooltip.offsetHeight;
  const markerX = marker.left + marker.width / 2 - wrapper.left;
  const markerY = marker.top + marker.height / 2 - wrapper.top;
  const x = Math.min(wrapper.width - tooltipWidth / 2 - 8,
    Math.max(tooltipWidth / 2 + 8, markerX));
  trendTooltip.style.left = `${x}px`;
  trendTooltip.style.top = `${Math.max(tooltipHeight + 8, markerY - 10)}px`;
}

function renderTrend() {
  const metricKey = trendMetrics[trendMetric.value] ? trendMetric.value : "hr";
  const metric = trendMetrics[metricKey];
  const hours = Number(trendRange.value) || 1;
  const end = Date.now();
  const start = end - hours * 60 * 60 * 1000;
  const readings = currentReadings
    .map((reading) => ({
      time: toMilliseconds(reading.t),
      value: reading[metricKey] === null || reading[metricKey] === undefined
        || reading[metricKey] === "" ? NaN : Number(reading[metricKey]),
    }))
    .filter((reading) => reading.time >= start && reading.time <= end
      && Number.isFinite(reading.value))
    .sort((left, right) => left.time - right.time);

  trendChartTitle.textContent = `${metric.label} ในช่วง ${hours} ชั่วโมงล่าสุด`;
  trendChartDescription.textContent = `กราฟแสดง ${readings.length} จุดข้อมูล หน่วย ${metric.unit}`;
  chartGrid.replaceChildren();
  trendPoints.replaceChildren();
  hideTrendTooltip();
  trendArea.setAttribute("d", "");
  trendLine.setAttribute("d", "");
  trendChart.classList.toggle("hidden", readings.length === 0);
  trendEmpty.classList.toggle("hidden", readings.length > 0);
  trendSummary.classList.toggle("hidden", readings.length === 0);
  if (readings.length === 0) {
    trendCount.textContent = "";
    trendLatest.textContent = "";
    trendLatestTime.textContent = "";
    trendStats.textContent = "";
    return;
  }

  const width = Math.max(320, Math.round(chartWrap.clientWidth));
  const height = 250;
  const margin = { top: 14, right: 68, bottom: 32, left: 14 };
  const plotWidth = width - margin.left - margin.right;
  const plotHeight = height - margin.top - margin.bottom;
  trendChart.setAttribute("viewBox", `0 0 ${width} ${height}`);
  const firstTime = readings[0].time;
  const lastTime = readings[readings.length - 1].time;
  const timePadding = firstTime === lastTime ? 30 * 60 * 1000 : 0;
  const chartStart = firstTime - timePadding;
  const chartEnd = lastTime + timePadding;

  const values = readings.map((reading) => reading.value);
  const minimum = Math.min(...values);
  const maximum = Math.max(...values);
  const spread = maximum - minimum || (metric.digits === 0 ? 4 : 0.4);
  const padding = spread * 0.15;
  const rawStep = (spread + padding * 2) / 4;
  const magnitude = 10 ** Math.floor(Math.log10(rawStep));
  const normalizedStep = rawStep / magnitude;
  const step = (normalizedStep <= 1 ? 1
    : normalizedStep <= 2 ? 2
      : normalizedStep <= 5 ? 5 : 10) * magnitude;
  const yMinimum = Math.floor((minimum - padding) / step) * step;
  const yMaximum = Math.ceil((maximum + padding) / step) * step;
  const tickCount = Math.max(1, Math.round((yMaximum - yMinimum) / step));
  const yAt = (value) => margin.top
    + ((yMaximum - value) / (yMaximum - yMinimum)) * plotHeight;
  const xAt = (time) => margin.left
    + ((time - chartStart) / (chartEnd - chartStart)) * plotWidth;

  chartGrid.append(createSvgElement("rect", {
    x: margin.left,
    y: margin.top,
    width: plotWidth,
    height: plotHeight,
    rx: 7,
    class: "chart-plot-background",
  }));
  if (Number.isFinite(metric.normalMin) && Number.isFinite(metric.normalMax)) {
    const bandTopVal = Math.min(yMaximum, metric.normalMax);
    const bandBotVal = Math.max(yMinimum, metric.normalMin);
    if (bandTopVal > bandBotVal) {
      const bandY = yAt(bandTopVal);
      const bandHeight = yAt(bandBotVal) - bandY;
      chartGrid.append(createSvgElement("rect", {
        x: margin.left,
        y: bandY,
        width: plotWidth,
        height: bandHeight,
        class: "chart-normal-band",
      }));
      if (metric.normalMax < yMaximum && metric.normalMax > yMinimum) {
        chartGrid.append(createSvgElement("line", {
          x1: margin.left, y1: yAt(metric.normalMax),
          x2: width - margin.right, y2: yAt(metric.normalMax),
          class: "chart-normal-edge",
        }));
      }
      if (metric.normalMin < yMaximum && metric.normalMin > yMinimum) {
        chartGrid.append(createSvgElement("line", {
          x1: margin.left, y1: yAt(metric.normalMin),
          x2: width - margin.right, y2: yAt(metric.normalMin),
          class: "chart-normal-edge",
        }));
      }
    }
  }
  for (let index = 0; index <= tickCount; index += 1) {
    const value = yMinimum + step * index;
    const y = yAt(value);
    chartGrid.append(
      createSvgElement("line", {
        x1: margin.left, y1: y, x2: width - margin.right, y2: y,
      }),
      createSvgElement("text", {
        x: width - margin.right + 10, y: y + 4, "text-anchor": "start",
      }, Number(value.toFixed(metric.digits)).toString()),
    );
  }

  const timeFormatter = new Intl.DateTimeFormat("th-TH", {
    hour: "2-digit",
    minute: "2-digit",
  });
  for (const fraction of [0, 0.5, 1]) {
    const time = chartStart + (chartEnd - chartStart) * fraction;
    const anchor = fraction === 0 ? "start" : fraction === 1 ? "end" : "middle";
    const x = margin.left + plotWidth * fraction;
    chartGrid.append(
      createSvgElement("line", {
        x1: x, y1: margin.top, x2: x, y2: height - margin.bottom,
        class: "chart-vertical",
      }),
      createSvgElement("text", {
        x, y: height - 8, "text-anchor": anchor,
      }, timeFormatter.format(new Date(time))),
    );
  }

  const coordinates = readings.map((reading) => ({
    x: xAt(reading.time),
    y: yAt(reading.value),
  }));
  const path = coordinates.map((point, index) => {
    const command = index === 0 ? "M" : "L";
    return `${command}${point.x.toFixed(1)},${point.y.toFixed(1)}`;
  }).join(" ");
  trendLine.setAttribute("d", path);
  if (coordinates.length > 1) {
    const baseline = height - margin.bottom;
    trendArea.setAttribute("d", `M${coordinates[0].x.toFixed(1)},${baseline} ${
      coordinates.map((point) => `L${point.x.toFixed(1)},${point.y.toFixed(1)}`).join(" ")
    } L${coordinates[coordinates.length - 1].x.toFixed(1)},${baseline} Z`);
  }
  for (const [index, reading] of readings.entries()) {
    const point = createSvgElement("circle", {
      cx: xAt(reading.time),
      cy: yAt(reading.value),
      r: index === readings.length - 1 ? 5 : 3.5,
      class: index === readings.length - 1 ? "trend-point is-latest" : "trend-point",
      tabindex: 0,
      "aria-label": `${formatTime(reading.time)} · ${
        formatValue(reading.value, metric.unit, metric.digits)
      }`,
    });
    point.append(createSvgElement("title", {}, `${formatTime(reading.time)} · ${
      formatValue(reading.value, metric.unit, metric.digits)
    }`));
    point.addEventListener("pointerenter", () => showTrendTooltip(reading, point, metric));
    point.addEventListener("pointerleave", hideTrendTooltip);
    point.addEventListener("focus", () => showTrendTooltip(reading, point, metric));
    point.addEventListener("blur", hideTrendTooltip);
    trendPoints.append(point);
  }

  const latest = readings[readings.length - 1];
  const average = values.reduce((sum, value) => sum + value, 0) / values.length;
  trendCount.textContent = `${readings.length} จุด`;
  trendLatest.textContent = formatValue(latest.value, metric.unit, metric.digits);
  trendLatestTime.textContent = timeFormatter.format(new Date(latest.time));
  trendStats.textContent = `ต่ำสุด ${formatValue(minimum, metric.unit, metric.digits)} · เฉลี่ย ${formatValue(average, metric.unit, metric.digits)} · สูงสุด ${formatValue(maximum, metric.unit, metric.digits)}`;
  trendSummary.setAttribute("aria-label", `${readings.length} จุดข้อมูล ค่าล่าสุด ${
    formatValue(latest.value, metric.unit, metric.digits)
  } เวลา ${formatTime(latest.time)}`);
}

function exportReadingsCsv() {
  if (currentReadings.length === 0) return;
  const escapeCell = (value) => {
    const text = value === null || value === undefined ? "" : String(value);
    return /[",\r\n]/.test(text) ? `"${text.replace(/"/g, '""')}"` : text;
  };
  const header = ["timestamp", "node_id", "hr", "spo2", "body_temp", "machine_temp", "finger"];
  const lines = [header.join(",")];
  for (const reading of currentReadings) {
    const ms = toMilliseconds(reading.t);
    const iso = ms ? new Date(ms).toISOString() : "";
    lines.push([
      iso,
      reading.node_id ?? "",
      reading.hr ?? "",
      reading.spo2 ?? "",
      reading.body_temp ?? "",
      reading.machine_temp ?? "",
      typeof reading.finger === "boolean" ? reading.finger : "",
    ].map(escapeCell).join(","));
  }
  const blob = new Blob([`\uFEFF${lines.join("\r\n")}`], { type: "text/csv;charset=utf-8" });
  const url = URL.createObjectURL(blob);
  const link = document.createElement("a");
  const stamp = new Date().toISOString().slice(0, 16).replace(/[-:T]/g, "");
  const nodeSuffix = nodeFilter.value && nodeFilter.value !== "all" ? `-${nodeFilter.value}` : "";
  link.href = url;
  link.download = `vsm-readings${nodeSuffix}-${stamp}.csv`;
  document.body.append(link);
  link.click();
  link.remove();
  URL.revokeObjectURL(url);
}

function showDemoDashboard() {
  const node1Values = [
    { hr: 71, spo2: 97, body_temp: 36.5, machine_temp: 30.1, finger: true },
    { hr: 73, spo2: 98, body_temp: 36.6, machine_temp: 30.4, finger: true },
    { hr: 72, spo2: 97, body_temp: 36.6, machine_temp: 30.7, finger: true },
    { hr: 75, spo2: 98, body_temp: 36.7, machine_temp: 30.5, finger: true },
    { hr: 74, spo2: 99, body_temp: 36.7, machine_temp: 30.8, finger: true },
    { hr: 72, spo2: 98, body_temp: 36.6, machine_temp: 31.0, finger: true },
    { hr: 76, spo2: 97, body_temp: 36.8, machine_temp: 31.2, finger: true },
    { hr: 74, spo2: 98, body_temp: 36.7, machine_temp: 31.0, finger: true },
    { hr: 73, spo2: 97, body_temp: 36.6, machine_temp: 31.4, finger: true },
    { hr: 75, spo2: 98, body_temp: 36.8, machine_temp: 31.6, finger: true },
    { hr: 72, spo2: 99, body_temp: 36.7, machine_temp: 31.3, finger: true },
    { hr: 74, spo2: 98, body_temp: 36.7, machine_temp: 31.8, finger: true },
  ];
  const node2Values = [
    { hr: 88, spo2: 96, body_temp: 37.1, machine_temp: 33.2, finger: true },
    { hr: 95, spo2: 95, body_temp: 37.4, machine_temp: 34.0, finger: true },
    { hr: 102, spo2: 94, body_temp: 37.7, machine_temp: 35.1, finger: true },
    { hr: 106, spo2: 93, body_temp: 37.9, machine_temp: 35.8, finger: true },
  ];
  const now = Date.now();
  const readings = [
    ...node1Values.map((value, index) => ({
      node_id: "node-1",
      ...value,
      t: Math.floor((now - (node1Values.length - index - 1) * 5 * 60 * 1000) / 1000),
    })),
    ...node2Values.map((value, index) => ({
      node_id: "node-2",
      ...value,
      t: Math.floor((now - (node2Values.length - index) * 4 * 60 * 1000) / 1000),
    })),
  ];

  loginView.classList.add("hidden");
  siteHeader.classList.remove("hidden");
  dashboardView.classList.remove("hidden");
  refreshIntervalWrap.classList.add("hidden");
  refreshButton.classList.add("hidden");
  logoutButton.classList.add("hidden");
  demoNotice.classList.remove("hidden");
  secureLabel.textContent = "โหมดตัวอย่าง · ไม่เชื่อมต่อ Cloud";
  document.querySelector("#identity").textContent = "ข้อมูลจำลอง · 2 โหนด (node-1 ปกติ, node-2 เฝ้าระวัง)";
  renderReadings([{ timestamp: now / 1000, data: readings }]);
}

async function refreshReadings() {
  if (!viewerSession) return;
  refreshButton.disabled = true;
  setMessage(dashboardMessage, "");
  try {
    const query = new URLSearchParams({
      userID: String(viewerSession.userID),
      limit: "100",
    });
    const response = await fetch(
      `${viewerSession.apiUrl}/measurements?${query}`,
      { headers: { Authorization: `Bearer ${viewerSession.token}` } },
    );
    const result = await readJson(response);
    if (response.status === 401) {
      signOut("เซสชันผู้ดูแลหมดอายุ กรุณาเข้าสู่ระบบอีกครั้ง");
      return;
    }
    if (!response.ok || !result.success) {
      throw new Error("โหลดข้อมูลไม่สำเร็จ กรุณากดรีเฟรชเพื่อลองอีกครั้ง");
    }
    renderReadings(Array.isArray(result.measurements) ? result.measurements : []);
  } catch (error) {
    setMessage(dashboardMessage, error instanceof TypeError
      ? "เชื่อมต่อไม่สำเร็จ กรุณาตรวจสอบ API ใบรับรอง HTTPS และ origin ในการตั้งค่า CORS"
      : error.message);
  } finally {
    refreshButton.disabled = false;
  }
}

function signOut(message = "") {
  if (refreshTimer) window.clearInterval(refreshTimer);
  refreshTimer = null;
  viewerSession = null;
  allReadings = [];
  currentReadings = [];
  updateNodeOptions([]);
  renderTrend();
  historyBody.replaceChildren();
  for (const config of metricCardConfig) {
    document.querySelector(config.valueId).textContent = "—";
    const card = document.querySelector(config.cardId);
    const badge = document.querySelector(config.badgeId);
    setPillState(card, "none");
    setPillState(badge, "none");
    badge.textContent = "รอข้อมูล";
  }
  updateSensorStrip(null);
  alertBanner.classList.add("hidden");
  alertBanner.textContent = "";
  exportCsvButton.classList.add("hidden");
  historyTableWrap.classList.add("hidden");
  emptyState.classList.remove("hidden");
  emptyState.textContent = "ยังไม่มีข้อมูลการวัด";
  document.querySelector("#updated-at").textContent = "ยังไม่มีการอัปเดต";
  setMessage(dashboardMessage, "");
  dashboardView.classList.add("hidden");
  siteHeader.classList.add("hidden");
  refreshIntervalWrap.classList.remove("hidden");
  refreshButton.classList.remove("hidden");
  logoutButton.classList.remove("hidden");
  demoNotice.classList.add("hidden");
  loginView.classList.remove("hidden");
  setMessage(loginMessage, message);
}

refreshButton.addEventListener("click", refreshReadings);
refreshIntervalSelect.addEventListener("change", restartRefreshTimer);
nodeFilter.addEventListener("change", applyNodeFilterAndRender);
exportCsvButton.addEventListener("click", exportReadingsCsv);
aiAnalyzeButton.addEventListener("click", runAiAnalysis);
trendMetric.addEventListener("change", renderTrend);
trendRange.addEventListener("change", renderTrend);
window.addEventListener("resize", renderTrend);
logoutButton.addEventListener("click", () => signOut());

const isLocalDemo = new URLSearchParams(location.search).get("demo") === "1"
  && ["localhost", "127.0.0.1"].includes(location.hostname);
if (isLocalDemo) showDemoDashboard();
