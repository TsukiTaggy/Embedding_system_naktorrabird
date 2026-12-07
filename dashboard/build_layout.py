"""Generate the NETPIE freeboard panes for the Charging Safety Monitor dashboard.

Writes dashboard/netpie_dashboard_layout.json containing only the "panes" list
(widgets and their settings). It contains NO datasource tokens or device keys,
so it is safe to commit. Layout follows dashboard/field-mapping.md section 5.

Usage (from the repo root):
    python dashboard/build_layout.py

To apply it, open the dashboard in the NETPIE portal, click Edit, and in the
browser console of the dashboard iframe run:
    cfg = freeboard.serialize(); cfg.panes = <panes JSON>; freeboard.loadDashboard(cfg)
then click Save. (Or rebuild the widgets by hand from field-mapping.md.)
"""

import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEV = 'EV_Gateway'
SHADOW = f'#["{DEV}"]["shadow"]'
FEED = f'#["{DEV}"]["feed"]'
STATUS = f'#["{DEV}"]["status"]'

_id = 0


def wid() -> str:
    global _id
    _id += 1
    return f"w{_id:03d}"


def shadow(field: str) -> str:
    return f'{SHADOW}["{field}"]'


def fmt(field: str, decimals: int, scale: float = 1.0) -> str:
    """Text value that shows an em dash instead of 0/undefined when a reading is missing."""
    scaled = "Number(v)" if scale == 1.0 else f"Number(v) * {scale}"
    return (f'(function (v) {{ return (v === null || v === undefined || v === "") ? "—" : '
            f'({scaled}).toFixed({decimals}); }})({shadow(field)})')


def text(title, value, units="", size="regular", sparkline=False):
    return {"type": "text_widget", "settings": {
        "title": title, "size": size, "value": value, "sparkline": sparkline,
        "animate": False, "units": units}}


def gauge(title, field, units, lo, hi, decimals=1, value=None, bands=None):
    """bands: list of (from, to, colour). Leave empty unless the band edges are agreed values."""
    return {"type": "gauge", "settings": {
        "title": title, "value": value or shadow(field), "units": units, "min_value": lo, "max_value": hi,
        "decimal": decimals, "human_friendly": False,
        "rangecolor": [{"from": str(a), "to": str(b), "color": c} for a, b, c in (bands or [])],
        "rangeonpercent": False}}


def indicator(title, value, on_color, off_color, on_text, off_text, blinking="false",
              off_text_expr=None, off_color_expr=""):
    """on_text/off_text are literals; off_text_expr / off_color_expr are JS expressions for the OFF state."""
    return {"type": "indicator", "settings": {
        "title": title, "value": value, "oncolor": on_color, "offcolor": off_color,
        "var_oncolor": "", "var_offcolor": off_color_expr, "blinking": blinking, "blinkfrequency": "2",
        "on_text": f'"{on_text}"', "off_text": off_text_expr or f'"{off_text}"'}}


def html(path: str, height: int):
    body = (HERE / "widgets" / path).read_text(encoding="utf-8")
    return {"type": "html", "settings": {"html": body, "height": height}}


def chart(title, fields, minutes, y_title, axes=1, step=False):
    return {"type": "Chart", "settings": {
        "title": title, "datasource": FEED, "filter": ",".join(fields),
        "query_range": f"{minutes}m" if minutes < 60 else f"{minutes // 60}h",
        "stricttimerange": False, "mode": "autoslide", "type": "step" if step else "line",
        "xaxis": "", "yaxis": y_title, "yzero": False, "marker": False, "colors": "",
        "totalyaxis": axes, "height_block": 3}}


FULL = 16      # wider than any screen: freeboard clamps a pane to the visible column count
HALF = 2       # metric panes; freeboard columns are about 220-240 px wide
MAX_COLS = 16  # freeboard picks the column count from the window width at load time


def pane(title, col_width, widgets):
    for w in widgets:
        w["id"] = wid()
        w["settings"]["id"] = w["id"]
    return {"title": title, "width": 1, "col_width": col_width, "widgets": widgets}


def place(panes):
    """Give every pane a row/col for each possible column count (1..MAX_COLS).

    Freeboard columns have a fixed width computed from the window width, so a
    pane cannot stretch. Full-width panes use FULL (clamped to the screen); the
    metric panes are HALF wide and packed as many per row as fit, which fills
    the width on even column counts and leaves at most one column on odd ones.
    Rows only give the order: gridster pushes overlapping panes down, so small
    row numbers pack the dashboard without gaps.
    """
    for p in panes:
        p["row"], p["col"] = {}, {}
    for cols in range(1, MAX_COLS + 1):
        row, slot = 1, 0
        per_row = max(1, cols // HALF)
        for p in panes:
            if p["col_width"] >= FULL:
                if slot:
                    row, slot = row + 1, 0
                p["row"][str(cols)], p["col"][str(cols)] = row, 1
                row += 1
            else:
                p["row"][str(cols)], p["col"][str(cols)] = row, 1 + slot * HALF if cols >= HALF else 1
                slot += 1
                if slot >= per_row:
                    row, slot = row + 1, 0
    return panes


# AI values are "no data" when the field is missing OR the Node link is down
# (validity.node_link === false): the firmware then sends 0 / false, not null.
# validity is passed whole (not ["node_link"]) so a missing validity object cannot throw.
_AI_ARGS = f'({shadow("ai_risk_score")}, {shadow("validity")}, {shadow("ai_hazard")})'
_AI_LINK = 'var link = (val && typeof val === "object") ? val.node_link : undefined; '
_AI_NODATA = '(link === false || v === null || v === undefined || v === "")'
AI_GAUGE_VALUE = (f'(function (v, val) {{ {_AI_LINK}return {_AI_NODATA} ? NaN : Number(v) * 100; }})'
                  f'{_AI_ARGS}')
AI_RAW_TEXT = (f'(function (v, val) {{ {_AI_LINK}return {_AI_NODATA} ? "—" : Number(v).toFixed(3); }})'
               f'{_AI_ARGS}')
AI_OFF_TEXT = (f'(function (v, val, hz) {{ {_AI_LINK}return link === false ? "NO AI DATA (Node offline)" : '
               f'hz === false ? "NORMAL (SAFE)" : "NO AI DATA"; }}){_AI_ARGS}')
AI_OFF_COLOR = (f'(function (v, val, hz) {{ {_AI_LINK}return (link !== false && hz === false) ? "#2E7D32" : "#9E9E9E"; }})'
                f'{_AI_ARGS}')

PANES = place([
    pane("1. System status", FULL, [
        html("state_banner.html", 3),
    ]),
    # On-device TinyML model on the Gateway. Band edges follow the firmware:
    # ai_hazard becomes true (auto power cut) at ai_risk_score >= 0.75.
    pane("2. AI (On-Device TinyML)", HALF, [
        gauge("AI Thermal Runaway Risk", "ai_risk_score", "%", 0, 100, decimals=1,
              value=AI_GAUGE_VALUE,
              # The gauge uses the FIRST band whose inclusive range holds the value, so
              # list red first: 75 -> red, 50 -> orange, below 50 -> green, no gaps.
              bands=[(75, 100, "#C62828"), (50, 75, "#F57C00"), (0, 50, "#2E7D32")]),
        # HAZARD is always shown when the Gateway says so. A "safe" reading is only
        # trusted while the Node link is up: with the Node offline the firmware
        # sends ai_hazard=false and ai_risk_score=0, which is "no data", not "safe".
        indicator("AI decision", f'{shadow("ai_hazard")} === true', "#C62828", "#2E7D32",
                  "HAZARD DETECTED", "NORMAL (SAFE)",
                  off_text_expr=AI_OFF_TEXT, off_color_expr=AI_OFF_COLOR),
        text("AI risk score (raw, 0–1)", AI_RAW_TEXT),
    ]),
    pane("3. Battery", HALF, [
        text("Battery surface temp (DS18B20)", fmt("temp_bat_c", 1), "°C", size="big"),
        gauge("Battery surface temp", "temp_bat_c", "°C", 0, 100),
        text("Temp rise rate dT/dt", fmt("temp_rate_c_per_s", 2), "°C/s"),
        chart("Battery temp & dT/dt (last 10 min)", ["temp_bat_c", "temp_rate_c_per_s"], 10, "°C | °C/s", axes=2),
    ]),
    pane("4. Fire / gas", HALF, [
        indicator("Flame (KY-026)", f'{shadow("flame_detected")} === true', "#C62828", "#9E9E9E",
                  "FLAME DETECTED", "No flame", blinking=f'{shadow("flame_detected")} === true'),
        text("Gas MQ-135 (raw ADC, uncalibrated - not ppm)", fmt("gas_raw", 0), "raw"),
        chart("Gas raw (last 10 min)", ["gas_raw"], 10, "raw ADC"),
    ]),
    pane("5. Charging", HALF, [
        text("Charging current (ACS712)", fmt("current_a", 2), "A", size="big"),
        gauge("Charging current", "current_a", "A", 0, 5, decimals=2),
        chart("Charging current (last 10 min)", ["current_a"], 10, "A"),
    ]),
    pane("6. Ambient (DHT11)", HALF, [
        text("Ambient temp", fmt("temp_ambient_c", 1), "°C"),
        text("Humidity", fmt("humidity_pct", 1), "%"),
        chart("Ambient (last 1 h)", ["temp_ambient_c", "humidity_pct"], 60, "°C | %", axes=2),
    ]),
    pane("7. Diagnostics", FULL, [
        html("sensor_health.html", 4),
        text("Node data age", fmt("node_age_ms", 1, scale=0.001), "s"),
        text("Node message #", fmt("node_sequence", 0)),
        text("Last button event (KY-004)",
             f'(function (v) {{ return v ? v : "—"; }})({shadow("button_event")})'),
        text("Gateway uptime", fmt("timestamp_ms", 0, scale=0.001), "s"),
        text("Contract version", fmt("schema_version", 0)),
        chart("Power cut / flame events (last 10 min)", ["power_cut", "flame_detected"], 10, "1 = on", step=True),
    ]),
])


def main() -> None:
    out = HERE / "netpie_dashboard_layout.json"
    out.write_text(json.dumps({"panes": PANES}, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"wrote dashboard/{out.name} ({sum(len(p['widgets']) for p in PANES)} widgets in {len(PANES)} panes)")


if __name__ == "__main__":
    main()
