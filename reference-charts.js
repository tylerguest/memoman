/* SPDX-License-Identifier: MIT */
"use strict";

(() => {
  const colors = ["--c1", "--c2", "--c3", "--c4", "--c5", "--fg", "--muted"].map(css);
  const ticks = "TSC ticks";
  const rangeLabels = (ranges) => ranges.map(([lo, hi]) => `${lo}–${hi}`);
  const seriesFor = (allocators, values, label = (a) => a.name) =>
    allocators.map((a, i) => ({label: label(a), data: values(a), color: colors[i % colors.length]}));

  function requestTiming(data) {
    return {
      labels: rangeLabels(data.ranges),
      datasets: seriesFor(data.allocators, (a) => a.ranges.map((r) => r.init_failed ? null : r.median))
        .map((series, i) => ({...series, ranges: data.allocators[i].ranges})),
    };
  }

  function codeSize(data) {
    const names = {tlsf: "Conte TLSF", umm: "umm_malloc"};
    return {
      labels: data.allocators.map((a) => names[a.key] || a.key),
      datasets: [{label: "Code bytes", data: data.allocators.map((a) => a.code_bytes),
        color: data.allocators.map((_, i) => colors[i % colors.length])}],
    };
  }

  const charts = [
    {id: "natural", file: "stress_natural", unit: ticks, data: requestTiming},
    {id: "mixed", file: "stress_mixed", unit: ticks, data: requestTiming},
    {id: "align", file: "stress_align", unit: ticks, type: "bar", data: (d) => ({
      labels: d.aligns.map((a) => `${a} B`),
      datasets: seriesFor(d.allocators, (a) => a.by_align.map((b) => b.mean_median),
        (a) => a.name + (a.honors_align ? "" : " *")),
    })},
    {id: "capacity", file: "stress_capacity", unit: "Arena filled (%)", max: 100, data: (d) => ({
      labels: rangeLabels(d.allocators[0].capacity.map((c) => [c.min, c.max])),
      datasets: seriesFor(d.allocators, (a) => a.capacity.map((c) => c.init_failed ? null : c.fill_pct)),
    })},
    {id: "tail", file: "stress_tail", unit: ticks, data: (d) => ({
      labels: ["p50", "p99", "p99.9", "p99.99"],
      datasets: seriesFor(d.allocators, (a) => ["p50", "p99", "p999", "p9999"].map((key) => a.tail.alloc[key])),
    })},
    {id: "size", file: "codesize", unit: "Bytes", type: "bar", data: codeSize},
    {id: "size-wasm", file: "codesize_wasm", unit: "Bytes", type: "bar", data: codeSize},
  ];

  async function draw(spec) {
    const canvas = document.getElementById(`ref-${spec.id}`);
    try {
      const response = await fetch(`bench/${spec.file}.json`);
      if (!response.ok) throw new Error(`HTTP ${response.status}`);
      const source = await response.json();
      const data = spec.data(source);
      const axis = {ticks: {color: css("--muted")}, grid: {color: css("--line")}};
      canvas.closest(".card").querySelector("p").append(` ${source.cpu || source.compiler}.`);
      new Chart(canvas, {
        type: spec.type || "line",
        data: {...data, datasets: data.datasets.map(({color, ...series}) => ({
          ...series, backgroundColor: color, borderColor: color, borderWidth: 2,
        }))},
        options: {
          maintainAspectRatio: false,
          animation: false,
          scales: {
            x: axis,
            y: {...axis, beginAtZero: true, max: spec.max,
              title: {display: true, text: spec.unit, color: css("--muted")}},
          },
          plugins: {
            legend: {display: data.datasets.length > 1, labels: {color: css("--fg"), boxWidth: 14}},
            tooltip: {callbacks: {afterLabel: ({dataset, dataIndex}) => {
              const range = dataset.ranges?.[dataIndex];
              return range && !range.init_failed ? `p10: ${range.p10} · p90: ${range.p90}` : "";
            }}},
          },
        },
      });
    } catch {
      const error = document.createElement("p");
      error.textContent = "Benchmark data unavailable.";
      canvas.replaceWith(error);
    }
  }

  const section = document.getElementById("measured-performance").parentElement;
  const observer = new IntersectionObserver(([entry]) => {
    if (!entry.isIntersecting) return;
    observer.disconnect();
    charts.forEach(draw);
  }, {rootMargin: "240px"});
  observer.observe(section);
})();
