#!/usr/bin/env python3
"""Generate packaging/grafana/meat3-dashboard.json (Grafana import, Prometheus data source).

    python3 tools/make_grafana_dashboard.py

One dashboard for any number of machines: pick hosts with the "instance" variable. Panels use
the sensor ids meat3 shows in its Overview, so they work for NVIDIA, AMD GPUs and AMD/Intel CPUs.
"""
import json
import os

DS = {"type": "prometheus", "uid": "${datasource}"}
SEL = 'instance=~"$instance"'
LEG = "{{instance}} {{sensor}}"
_id = [0]


def panel(title, expr, unit, x, y, w=12, h=8, legend=LEG, kind="timeseries", extra=None):
    _id[0] += 1
    p = {"id": _id[0], "type": kind, "title": title, "datasource": DS,
         "gridPos": {"x": x, "y": y, "w": w, "h": h},
         "targets": [{"refId": chr(65 + i), "expr": e,
                      "legendFormat": legend[i] if isinstance(legend, list) else legend, "datasource": DS}
                     for i, e in enumerate(expr if isinstance(expr, list) else [expr])],
         "fieldConfig": {"defaults": {"unit": unit, "custom": {"lineWidth": 1, "fillOpacity": 8}}, "overrides": []},
         "options": {"legend": {"displayMode": "table", "placement": "bottom", "calcs": ["lastNotNull", "max", "mean"]},
                     "tooltip": {"mode": "multi", "sort": "desc"}}}
    if extra:
        p.update(extra)
    return p


def row(title, y):
    _id[0] += 1
    return {"id": _id[0], "type": "row", "title": title, "collapsed": False, "gridPos": {"x": 0, "y": y, "w": 24, "h": 1}}


GPU_TEMP = r'nv\d+\.t\.(gpu|hotspot|mem)|amdgpu\d+\.gm\.temperature_(edge|hotspot|mem)'
GPU_POWER = r'nv\d+\.pwr\.board_real|amdgpu\d+\.gm\.(average|current)_socket_power|amdgpu\d+\.vrm\.real_power'
GPU_CLK = r'nv\d+\.clk\.(gpc|mem_eff)|amdgpu\d+\.gm\.(average|current)_(gfxclk|uclk)_frequency'
GPU_LOAD = r'nv\d+\.(util|load)\.gpu|amdgpu\d+\.gm\.average_gfx_activity'
CPU_TEMP = r'cpu\d*\.(k10temp\.temp1|temp\.tctl|cores\.temp_max)|cpu\d+\.coretemp_[^.]+\.temp1'
CPU_POWER = r'cpu\d*\.(pmt\.ppt|rapl\.intel_rapl_0|pwr\.package)'
CPU_CLK = r'cpu\d*\.clk\.(eff_avg|eff_max)'
CPU_LOAD = r'cpu\d*\.util\.total'

y = 0
panels = [
    # meat3_up: daemon reachable; up: meat3-web itself scraped (meat3_up vanishes when it's down)
    panel("Up", [f"meat3_up{{{SEL}}}", f'min by (instance) (up{{{SEL}}})'], "none", 0, y, 6, 4,
          ["{{instance}} daemon", "{{instance}} web"], "stat",
          {"options": {"colorMode": "background", "graphMode": "none", "reduceOptions": {"calcs": ["lastNotNull"]}},
           "fieldConfig": {"defaults": {"mappings": [{"type": "value", "options": {"0": {"text": "down", "color": "red"},
                                                                                  "1": {"text": "up", "color": "green"}}}]},
                           "overrides": []}}),
    panel("Hottest sensor per machine", f'max by (instance) (meat3_temperature_celsius{{{SEL}}})', "celsius",
          6, y, 6, 4, "{{instance}}", "stat",
          {"options": {"colorMode": "value", "graphMode": "area", "reduceOptions": {"calcs": ["lastNotNull"]}},
           "fieldConfig": {"defaults": {"unit": "celsius", "thresholds": {"mode": "absolute", "steps": [
               {"color": "green", "value": None}, {"color": "orange", "value": 80}, {"color": "red", "value": 95}]}},
                           "overrides": []}}),
    # one source per device (max), then summed per machine: the regexes list alternatives for the same
    # chip (CPU PPT vs RAPL package, AMD GPU firmware vs VRM power) that must not be added up
    panel("GPU / CPU power", [f'sum by (instance) (max by (instance, device) (meat3_power_watts{{{SEL},id=~`{GPU_POWER}`}}))',
                              f'sum by (instance) (max by (instance, device) (meat3_power_watts{{{SEL},id=~`{CPU_POWER}`}}))'],
          "watt", 12, y, 12, 4, ["{{instance}} GPU", "{{instance}} CPU"], "stat",
          {"options": {"colorMode": "value", "graphMode": "area", "reduceOptions": {"calcs": ["lastNotNull"]}}}),
]
y += 4
panels.append(row("GPU", y)); y += 1
panels += [panel("GPU temperatures", f'meat3_temperature_celsius{{{SEL},id=~`{GPU_TEMP}`}}', "celsius", 0, y),
           panel("GPU power", f'meat3_power_watts{{{SEL},id=~`{GPU_POWER}`}}', "watt", 12, y)]
y += 8
panels += [panel("GPU clocks", f'meat3_frequency_hertz{{{SEL},id=~`{GPU_CLK}`}}', "hertz", 0, y),
           panel("GPU load", f'meat3_percent{{{SEL},id=~`{GPU_LOAD}`}}', "percent", 12, y)]
y += 8
panels.append(row("CPU", y)); y += 1
panels += [panel("CPU temperature", f'meat3_temperature_celsius{{{SEL},id=~`{CPU_TEMP}`}}', "celsius", 0, y),
           panel("CPU power", f'meat3_power_watts{{{SEL},id=~`{CPU_POWER}`}}', "watt", 12, y)]
y += 8
panels += [panel("CPU clock (effective)", f'meat3_frequency_hertz{{{SEL},id=~`{CPU_CLK}`}}', "hertz", 0, y),
           panel("CPU usage", f'meat3_percent{{{SEL},id=~`{CPU_LOAD}`}}', "percent", 12, y)]
y += 8
panels.append(row("Motherboard", y)); y += 1
panels += [panel("Board temperatures", f'meat3_temperature_celsius{{{SEL},id=~`board\\..*`}}', "celsius", 0, y),
           panel("Fans", f'meat3_fan_speed_rpm{{{SEL}}} > 0', "rpm", 12, y),
           ]
y += 8
panels += [panel("Supply rails", f'meat3_voltage_volts{{{SEL},id=~`board\\..*`,sensor=~`\\+(12|5|3\\.3)V`}}',
                 "volt", 0, y),
           panel("CPU / memory voltages", f'meat3_voltage_volts{{{SEL},id=~`board\\..*`,sensor=~"Vcore|.*SoC.*|.*VDDIO.*|.*Misc.*"}}',
                 "volt", 12, y)]
y += 8
panels.append(row("Storage", y)); y += 1
panels += [panel("Drive temperatures", f'meat3_temperature_celsius{{{SEL},id=~`storage\\..*`}}',
                 "celsius", 0, y, legend="{{instance}} {{group}} {{sensor}}"),
           panel("Drive throughput", f'meat3_throughput_bytes_per_second{{{SEL},id=~`storage\\..*`}}',
                 "Bps", 12, y, legend="{{instance}} {{group}} {{sensor}}")]
y += 8
panels += [panel("NVMe life remaining", f'meat3_percent{{{SEL},id=~`storage\\..*\\.smart\\.left`}}', "percent",
                 0, y, 8, 6, "{{instance}} {{group}}", "bargauge",
                 {"fieldConfig": {"defaults": {"unit": "percent", "min": 0, "max": 100, "thresholds": {
                     "mode": "absolute", "steps": [{"color": "red", "value": None}, {"color": "orange", "value": 10},
                                                   {"color": "green", "value": 30}]}}, "overrides": []},
                  "options": {"displayMode": "lcd", "orientation": "horizontal", "reduceOptions": {"calcs": ["lastNotNull"]}}}),
           panel("Total written", f'meat3_size_bytes{{{SEL},id=~`storage\\..*\\.smart\\.written`}}', "decbytes",
                 8, y, 8, 6, "{{instance}} {{group}}", "bargauge",
                 {"options": {"displayMode": "basic", "orientation": "horizontal", "reduceOptions": {"calcs": ["lastNotNull"]}}}),
           panel("Media errors / unsafe shutdowns",
                 [f'meat3_value{{{SEL},id=~`storage\\..*\\.smart\\.(media_err|unsafe|a5|a197)`}}'],
                 "none", 16, y, 8, 6, "{{instance}} {{group}} {{sensor}}", "table",
                 {"options": {"showHeader": True}, "transformations": [{"id": "reduce", "options": {"reducers": ["lastNotNull"]}}]})]

y += 6
panels.append(row("Network", y)); y += 1
NET_LEG = "{{instance}} {{group}} {{sensor}}"
panels += [panel("Network bandwidth", f'meat3_throughput_bytes_per_second{{{SEL},id=~`net\\.[^.]+\\.(rx|tx)`,id!~`net\\.total\\..*`}} * 8',
                 "bps", 0, y, legend=NET_LEG),
           panel("Link utilisation / TCP retransmits", f'meat3_percent{{{SEL},id=~`net\\..*\\.(util|retrans)`}}',
                 "percent", 12, y, legend=NET_LEG)]
y += 8
panels += [panel("Downloaded / uploaded since boot", f'meat3_size_bytes{{{SEL},id=~`net\\..*_total`}}', "decbytes",
                 0, y, 12, 6, NET_LEG, "bargauge",
                 {"options": {"displayMode": "basic", "orientation": "horizontal", "reduceOptions": {"calcs": ["lastNotNull"]}}}),
           panel("Network errors / drops (per minute)", f'rate(meat3_value{{{SEL},id=~`net\\..*\\.(errors|drops)`}}[5m]) * 60',
                 "none", 12, y, 12, 6, NET_LEG)]

# Wendy's Double Baconator (the WDB layer's statistics, sensors baconator.*). Everything but the percent and the
# handover times lands in meat3_value (no base unit); handover ms are exported in seconds. A row's series vanish
# while no game runs (all but baconator.games), so panels show "No data" then.
def bcn(sid, extra=""):
    return f'meat3_value{{{SEL},id="baconator.{sid}"{extra}}}'
def states(title, sid, x, y, mapping):
    return panel(title, bcn(sid), "none", x, y, 8, 6, "{{instance}}", "state-timeline",
                 {"fieldConfig": {"defaults": {"mappings": [{"type": "value", "options": mapping}],
                                               "custom": {"fillOpacity": 70, "lineWidth": 0}},
                                  "overrides": []},
                  "options": {"legend": {"showLegend": False}, "showValue": "auto", "mergeValues": True}})
STACK = {"fieldConfig": {"defaults": {"unit": "suffix: fps", "custom": {"lineWidth": 1, "fillOpacity": 40,
                                                                   "stacking": {"mode": "normal", "group": "A"}}},
                         "overrides": [{"matcher": {"id": "byRegexp", "options": ".*total.*"},
                                        "properties": [{"id": "custom.stacking", "value": {"mode": "none", "group": "A"}},
                                                       {"id": "custom.fillOpacity", "value": 0},
                                                       {"id": "custom.lineStyle", "value": {"fill": "dash", "dash": [10, 10]}}]}]}}
y += 6
panels.append(row("Wendy's Double Baconator", y)); y += 1
panels += [panel("Frames per second by GPU", [bcn("fps_a"), bcn("fps_b"),
                                              f'sum by (instance) (meat3_value{{{SEL},id=~`baconator\\.fps_[ab]`}})'],
                 "none", 0, y, 12, 8,
                 ["{{instance}} GPU A", "{{instance}} GPU B", "{{instance}} total"], extra=STACK),
           panel("Handover time (GPU B to GPU A)",
                 [f'meat3_duration_seconds{{{SEL},id="baconator.handover_p50"}}',
                  f'meat3_duration_seconds{{{SEL},id="baconator.handover_p99"}}'],
                 "s", 12, y, 12, 8, ["{{instance}} p50", "{{instance}} p99"])]
y += 8
panels += [states("AFR", "afr", 0, y, {"0": {"text": "off", "color": "text"}, "1": {"text": "on", "color": "green"}}),
           states("Device B", "b_degraded", 8, y, {"0": {"text": "healthy", "color": "green"},
                                                    "1": {"text": "degraded", "color": "red"}}),
           panel("Command buffers skipped by the other GPU",
                 f'meat3_percent{{{SEL},id="baconator.skipped_pct"}}', "percent", 16, y, 8, 6)]
y += 6
panels += [panel("Failed handovers (per minute)", f'rate({bcn("handover_fail")}[5m]) * 60', "none", 0, y, 12, 6,
                 "{{instance}}"),
           panel("Games running", bcn("games"), "none", 12, y, 12, 6, "{{instance}}",
                 extra={"fieldConfig": {"defaults": {"unit": "none", "decimals": 0,
                                                     "custom": {"lineWidth": 1, "fillOpacity": 20, "drawStyle": "line",
                                                                "lineInterpolation": "stepAfter"}},
                                        "overrides": []}})]
y += 6

# Stage 2b series: frame age and its split (ms exported as seconds), the pacer, the deferred present, the handover
# volume and the work forced onto both GPUs. Series with no line behind them (the layer writes AFR_LAT, AFR_PACE,
# AFR_RESULTS and AFR_DEP_TOTAL only when the feature runs) show "No data".
def bdur(sid):
    return f'meat3_duration_seconds{{{SEL},id="baconator.{sid}"}}'
LAT_STACK = {"fieldConfig": {"defaults": {"unit": "s", "custom": {"lineWidth": 1, "fillOpacity": 40,
                                                                  "stacking": {"mode": "normal", "group": "A"}}},
                             "overrides": []}}
panels += [panel("Frame age at present (first submit to present)", [bdur("lat_age_p50"), bdur("lat_age_p99")], "s",
                 0, y, 12, 8, ["{{instance}} p50", "{{instance}} p99"]),
           panel("Where the frame age goes (mean)", [bdur(f"lat_{n}") for n in ("render", "queue", "xfer", "hold", "other")],
                 "s", 12, y, 12, 8, ["{{instance}} " + n for n in ("rendering", "waiting behind frames", "copy from B",
                                                                    "pacer hold", "other")], extra=LAT_STACK)]
y += 8
panels += [panel("Pacer hold p99", bdur("pace_hold"), "s", 0, y, 8, 6, "{{instance}}"),
           panel("Frame interval unevenness", f'meat3_percent{{{SEL},id="baconator.pace_uneven"}}', "percent", 8, y, 8, 6,
                 "{{instance}}"),
           panel("Work forced onto both GPUs", [f'meat3_percent{{{SEL},id="baconator.both_pct"}}',
                                                 f'meat3_percent{{{SEL},id="baconator.both_top_pct"}}'], "percent",
                 16, y, 8, 6, ["{{instance}} of all command buffers", "{{instance}} main reason's share"])]
y += 6
panels += [panel("Handover bandwidth", f'meat3_throughput_bytes_per_second{{{SEL},id="baconator.handover_mb_s"}}', "Bps",
                 0, y, 8, 6, "{{instance}}"),
           panel("Handed over per frame / persistent data per frame (recon)",
                 [f'meat3_size_bytes{{{SEL},id="baconator.handover_mb_frame"}}',
                  f'meat3_size_bytes{{{SEL},id="baconator.dep_mb_frame"}}'], "decbytes", 8, y, 8, 6,
                 ["{{instance}} handed over", "{{instance}} persistent"]),
           panel("Deferred present depth / frames queued", [bcn("depth"), bcn("queued")], "none", 16, y, 8, 6,
                 ["{{instance}} depth", "{{instance}} queued"])]
y += 6
panels += [states("Transport", "transport", 0, y, {"1": {"text": "memcpy", "color": "orange"},
                                                      "2": {"text": "host pointer", "color": "yellow"},
                                                      "3": {"text": "dmabuf", "color": "green"}}),
           states("Per-game profile", "profile", 8, y, {"0": {"text": "global settings", "color": "blue"},
                                                          "1": {"text": "own profile", "color": "purple"}}),
           states("Frame-start gate site", "gate_site", 16, y, {"0": {"text": "nowhere", "color": "text"},
                                                                  "1": {"text": "game's present", "color": "yellow"},
                                                                  "2": {"text": "frame-end wait (token)", "color": "green"}})]
y += 6
# Wave 3: dependency synchronisation between the devices, the gate, the on-screen cadence (image times), GPU A
panels += [panel("Synchronised between the devices, per frame", f'meat3_size_bytes{{{SEL},id="baconator.sync_mb_frame"}}',
                 "decbytes", 0, y, 8, 6, "{{instance}}"),
           panel("Frames delayed by the gate", f'meat3_percent{{{SEL},id="baconator.gate_delayed"}}', "percent", 8, y, 8, 6,
                 "{{instance}}"),
           panel("On-screen cadence unevenness (image times)", f'meat3_percent{{{SEL},id="baconator.img_uneven"}}', "percent",
                 16, y, 8, 6, "{{instance}}")]
y += 6
panels += [panel("Synchronisation time per frame", bdur("sync_ms_frame"), "s", 0, y, 8, 6, "{{instance}}"),
           panel("GPU A (index in the game's device list)", bcn("gpu_a"), "none", 8, y, 8, 6, "{{instance}}")]
y += 6

dash = {
    "title": "meat³ hardware",
    "uid": "meat3-hardware",
    "tags": ["meat3", "hardware"],
    "timezone": "browser",
    "schemaVersion": 39,
    "version": 1,
    "refresh": "10s",
    "time": {"from": "now-1h", "to": "now"},
    "templating": {"list": [
        {"name": "datasource", "type": "datasource", "query": "prometheus", "label": "Data source"},
        {"name": "instance", "type": "query", "label": "Machine", "datasource": DS,
         "query": {"query": "label_values(meat3_up, instance)", "refId": "q"},
         "definition": "label_values(meat3_up, instance)", "multi": True, "includeAll": True,
         "current": {"text": "All", "value": "$__all"}, "refresh": 2},
    ]},
    "panels": panels,
    "description": "meat³ (github.com/warrenhall-cilix/meat3) sensors via meat3-web /metrics",
}

out = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "packaging", "grafana", "meat3-dashboard.json")
os.makedirs(os.path.dirname(out), exist_ok=True)
with open(out, "w") as f:
    json.dump(dash, f, indent=1)
    f.write("\n")
print(f"wrote {out} ({len(panels)} panels)")
