#!/usr/bin/env python3
"""
tools/sim/gen_nightly_report.py

Phase C M3.11 (WP-C10): Generate a 100% self-contained, zero-external-link
`nightly_report.html` from `dw8-bot-matrix-results/v1` and `dw8-coverage-ledger/v1`
(plus optional baseline JSON for regression deltas).

Self-containment guarantee:
  - ZERO external http://, https://, or protocol-relative // URLs in any HTML
    resource attribute (<script src>, <link href>, <img src>, <iframe>, etc.)
    or CSS url() / @import rules.
  - All CSS and interactive filtering JS are inlined.
  - Small local screenshots (<= max_embed_bytes) are embedded as base64 data URIs.
  - Diagnostic `.zip` bundles and logs use local relative or file:// links.

Usage:
  python3 tools/sim/gen_nightly_report.py
      --matrix-results PATH --coverage-ledger PATH --out PATH
      [--baseline PATH] [--max-embed-bytes 262144]
  python3 tools/sim/gen_nightly_report.py --verify-only PATH
"""

from __future__ import annotations

import argparse
import base64
import html
import json
import mimetypes
import re
import sys
from datetime import datetime, timezone
from html.parser import HTMLParser
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SSIM_THRESHOLD = 0.985
PSNR_THRESHOLD_DB = 35.0
RSS_SLOPE_THRESHOLD_MIB = 0.50
RSS_PEAK_THRESHOLD_MIB = 3276.8  # 3.20 GiB
DEFAULT_MAX_EMBED_BYTES = 256 * 1024

EXTERNAL_URL_RE = re.compile(r"^\s*(?:https?:|//)", flags=re.IGNORECASE)
CSS_EXT_URL_RE = re.compile(
    r"(?:@import\s+(?:url\(\s*)?['\"]?\s*(?:https?:|//)|url\(\s*['\"]?\s*(?:https?:|//))",
    flags=re.IGNORECASE,
)
RAW_EXT_TAG_RE = re.compile(
    r"<\s*(?:script|link|img|iframe|source|video|audio|object|embed)\b[^>]*?\b(?:src|href|data|poster|srcset)\s*=\s*['\"]?\s*(?:https?:|//)",
    flags=re.IGNORECASE,
)


class _SelfContainmentParser(HTMLParser):
    RESOURCE_ATTRS = {"src", "href", "poster", "data", "action", "background"}

    def __init__(self) -> None:
        super().__init__(convert_charrefs=True)
        self.violations: List[str] = []
        self._in_style = False

    def handle_starttag(self, tag: str, attrs: List[Tuple[str, Optional[str]]]) -> None:
        t = tag.lower()
        if t == "style":
            self._in_style = True
        for name, val in attrs:
            if val is None:
                continue
            an = name.lower()
            if an in self.RESOURCE_ATTRS and EXTERNAL_URL_RE.match(val):
                self.violations.append(f"external URL in <{t} {an}={val!r}>")
            elif an == "srcset":
                for part in val.split(","):
                    url_tok = part.strip().split(" ", 1)[0]
                    if EXTERNAL_URL_RE.match(url_tok):
                        self.violations.append(f"external URL in <{t} srcset={url_tok!r}>")
            elif an == "style" and CSS_EXT_URL_RE.search(val):
                self.violations.append(f"external CSS URL in <{t} style=...>")

    def handle_endtag(self, tag: str) -> None:
        if tag.lower() == "style":
            self._in_style = False

    def handle_data(self, data: str) -> None:
        if self._in_style and CSS_EXT_URL_RE.search(data):
            self.violations.append("external CSS url()/@import inside <style>")


def verify_html_self_contained(html_text: str) -> List[str]:
    """Return list of external-link violations (empty list == strictly self-contained)."""
    parser = _SelfContainmentParser()
    parser.feed(html_text)
    parser.close()
    violations = list(parser.violations)
    for m in RAW_EXT_TAG_RE.finditer(html_text):
        snippet = m.group(0)[:120]
        entry = f"raw external resource tag: {snippet}"
        if not any(snippet[:24] in v for v in violations):
            violations.append(entry)
    return violations


def _esc(val: Any) -> str:
    return html.escape("" if val is None else str(val), quote=True)


def _format_local_href(raw_path: str) -> str:
    """Return safe local href (never http/https)."""
    p = raw_path.strip()
    if not p:
        return ""
    if EXTERNAL_URL_RE.match(p):
        return ""
    if p.startswith("file://"):
        return p
    if p.startswith("/") or (len(p) >= 3 and p[1] == ":" and p[2] in ("/", "\\")):
        norm = p.replace("\\", "/")
        return "file://" + (norm if norm.startswith("/") else "/" + norm)
    return p.replace("\\", "/")


def _maybe_embed_image(raw_path: str, max_embed_bytes: int) -> Optional[str]:
    if not raw_path:
        return None
    p = Path(raw_path)
    if not p.is_file():
        return None
    try:
        sz = p.stat().st_size
        if sz <= 0 or sz > max_embed_bytes:
            return None
        mime, _ = mimetypes.guess_type(p.name)
        if not mime or not mime.startswith("image/"):
            mime = "image/png"
        b64 = base64.b64encode(p.read_bytes()).decode("ascii")
        return f"data:{mime};base64,{b64}"
    except OSError:
        return None


def _compute_run_metrics(matrix: Dict[str, Any]) -> Dict[str, Optional[float]]:
    scenes = [s for s in matrix.get("scenes", []) if isinstance(s, dict)]
    ssims = [float(s["dxvk_ssim"]) for s in scenes if isinstance(s.get("dxvk_ssim"), (int, float))]
    psnrs = [float(s["dxvk_psnr"]) for s in scenes if isinstance(s.get("dxvk_psnr"), (int, float))]
    rss_vals = [float(s["rss_peak_mib"]) for s in scenes if isinstance(s.get("rss_peak_mib"), (int, float))]
    fps_vals = [float(s["avg_fps"]) for s in scenes if isinstance(s.get("avg_fps"), (int, float))]
    ms_vals = [float(s["avg_frame_ms"]) for s in scenes if isinstance(s.get("avg_frame_ms"), (int, float))]
    w_vals = [float(s["est_watts"]) for s in scenes if isinstance(s.get("est_watts"), (int, float))]
    soak = matrix.get("rss_soak") if isinstance(matrix.get("rss_soak"), dict) else {}

    def _avg(xs: List[float]) -> Optional[float]:
        return round(sum(xs) / len(xs), 4) if xs else None

    return {
        "avg_fps": float(matrix["avg_fps"]) if isinstance(matrix.get("avg_fps"), (int, float)) else _avg(fps_vals),
        "avg_frame_ms": float(matrix["avg_frame_ms"]) if isinstance(matrix.get("avg_frame_ms"), (int, float)) else _avg(ms_vals),
        "est_watts": float(matrix["est_watts"]) if isinstance(matrix.get("est_watts"), (int, float)) else _avg(w_vals),
        "rss_peak_mib": float(soak["peak_mib"]) if isinstance(soak.get("peak_mib"), (int, float)) else (max(rss_vals) if rss_vals else None),
        "rss_slope_mib": float(soak["slope_mib_per_battle"]) if isinstance(soak.get("slope_mib_per_battle"), (int, float)) else None,
        "avg_ssim": _avg(ssims),
        "min_ssim": min(ssims) if ssims else None,
        "avg_psnr": _avg(psnrs),
    }


def _render_regression_rows(cur: Dict[str, Optional[float]], base: Optional[Dict[str, Any]]) -> str:
    if not base:
        return '<tr><td colspan="5" class="muted">No baseline JSON provided.</td></tr>'
    specs = [
        ("avg_fps", "Avg FPS", True, 2, ""),
        ("avg_frame_ms", "Avg Frame Time", False, 2, " ms"),
        ("est_watts", "Est. Power", False, 2, " W"),
        ("rss_peak_mib", "Peak RSS", False, 1, " MiB"),
        ("avg_ssim", "Mean DXVK SSIM", True, 4, ""),
        ("avg_psnr", "Mean DXVK PSNR", True, 2, " dB"),
    ]
    rows: List[str] = []
    for key, label, higher_is_better, digits, unit in specs:
        bv = base.get(key)
        cv = cur.get(key)
        if not isinstance(bv, (int, float)) and not isinstance(cv, (int, float)):
            continue
        b_str = f"{float(bv):.{digits}f}{unit}" if isinstance(bv, (int, float)) else "n/a"
        c_str = f"{float(cv):.{digits}f}{unit}" if isinstance(cv, (int, float)) else "n/a"
        if isinstance(bv, (int, float)) and isinstance(cv, (int, float)):
            delta = float(cv) - float(bv)
            d_str = f"{delta:+.{digits}f}{unit}"
            if abs(delta) < 1e-6:
                cls = "muted"
                tag = "FLAT"
            elif (delta > 0 and higher_is_better) or (delta < 0 and not higher_is_better):
                cls = "ok"
                tag = "BETTER"
            else:
                cls = "bad"
                tag = "REGRESSED"
        else:
            d_str = "n/a"
            cls = "muted"
            tag = "N/A"
        rows.append(
            f"<tr><td>{_esc(label)}</td><td>{_esc(b_str)}</td><td>{_esc(c_str)}</td>"
            f'<td class="{cls}">{_esc(d_str)}</td><td><span class="pill {cls}">{_esc(tag)}</span></td></tr>'
        )
    return "\n".join(rows) if rows else '<tr><td colspan="5" class="muted">No overlapping baseline metrics.</td></tr>'


def _fmt_duration(seconds: Any) -> str:
    if not isinstance(seconds, (int, float)):
        return "n/a"
    s = int(max(0, round(float(seconds))))
    h, rem = divmod(s, 3600)
    m, sec = divmod(rem, 60)
    return f"{h}h {m:02d}m {sec:02d}s" if h > 0 else f"{m}m {sec:02d}s"


def _render_zip_link(sc: Dict[str, Any]) -> str:
    parts: List[str] = []
    zp = str(sc.get("diag_zip_path") or "").strip()
    if zp:
        href = _format_local_href(zp)
        if href:
            parts.append(f'<a href="{_esc(href)}">{_esc(Path(zp).name or "diag.zip")}</a>')
    lp = str(sc.get("log_path") or "").strip()
    if lp:
        href = _format_local_href(lp)
        if href:
            parts.append(f'<a href="{_esc(href)}">log</a>')
    return " · ".join(parts) if parts else '<span class="muted">none</span>'


def build_nightly_report_html(
    matrix: Dict[str, Any],
    ledger: Dict[str, Any],
    baseline: Optional[Dict[str, Any]] = None,
    max_embed_bytes: int = DEFAULT_MAX_EMBED_BYTES,
) -> str:
    scenes = [s for s in matrix.get("scenes", []) if isinstance(s, dict)]
    vc = ledger.get("verdict_counts", {})
    n_pass = int(vc.get("PASS", 0))
    n_flaky = int(vc.get("FLAKY", 0))
    n_nav = int(vc.get("NAV_FAIL", 0))
    n_fail = int(vc.get("FAIL", 0))

    product_fails = [s for s in scenes if s.get("verdict") == "FAIL"]
    nav_fails = [s for s in scenes if s.get("verdict") == "NAV_FAIL"]
    flakies = [s for s in scenes if s.get("verdict") == "FLAKY"]
    visual_issues = [
        s for s in scenes
        if (isinstance(s.get("dxvk_ssim"), (int, float)) and float(s["dxvk_ssim"]) < SSIM_THRESHOLD)
        or (isinstance(s.get("dxvk_psnr"), (int, float)) and float(s["dxvk_psnr"]) < PSNR_THRESHOLD_DB)
        or s.get("fail_class") == "VISUAL_ARTIFACT_FAIL"
    ]

    cur = _compute_run_metrics(matrix)
    w2_miss = matrix.get("wave2_pso_misses")
    max_vuid = matrix.get("max_vuid")
    max_viol = matrix.get("max_sim_viol")
    cov_ok = bool(ledger.get("overall_pass") is True)
    overall_ok = cov_ok and n_fail == 0 and n_nav == 0 and (w2_miss in (0, None)) and (max_vuid in (0, None)) and (max_viol in (0, None))

    rt = ledger.get("runtime", {})
    offline = ledger.get("offline", {})
    unbound = rt.get("unbound_shaders", {})

    def _cov_row(label: str, item: Dict[str, Any], extra: str = "") -> str:
        cov = item.get("covered", 0)
        tot = item.get("total", 0)
        pct = item.get("coverage_pct", 0.0)
        ok = bool(item.get("ok"))
        cls = "ok" if ok else "bad"
        miss = item.get("missing_names") or item.get("missing_families") or item.get("missing_ids") or []
        miss_txt = ", ".join(str(x) for x in miss[:6]) + (f" (+{len(miss)-6})" if len(miss) > 6 else "")
        if extra:
            miss_txt = extra if not miss_txt else f"{extra}; {miss_txt}"
        return (
            f"<tr><td>{_esc(label)}</td><td>{cov} / {tot}</td><td>{pct:.2f}%</td>"
            f'<td><span class="pill {cls}">{"PASS" if ok else "FAIL"}</span></td>'
            f'<td class="muted">{_esc(miss_txt or "—")}</td></tr>'
        )

    ov = rt.get("overlay_316869e", {})
    ov_ok = bool(ov.get("ok"))
    cov_rows = "\n".join([
        f'<tr><td>Offline Corpus</td><td>—</td><td>{float(offline.get("coverage_pct", 0.0)):.2f}%</td>'
        f'<td><span class="pill {"ok" if offline.get("ok") else "bad"}">{"PASS" if offline.get("ok") else "FAIL"}</span></td>'
        f'<td class="muted">corrupt={_esc(offline.get("total_corrupt"))}</td></tr>',
        _cov_row("Stages (runtime)", rt.get("stages", {})),
        _cov_row("Officers (runtime)", rt.get("officers", {})),
        _cov_row("Weapons (runtime)", rt.get("weapons", {})),
        _cov_row("DLC (runtime)", rt.get("dlc", {})),
        f'<tr><td>316869E.bin overlay</td><td>{"1 / 1" if ov_ok else "0 / 1"}</td><td>{"100.00%" if ov_ok else "0.00%"}</td>'
        f'<td><span class="pill {"ok" if ov_ok else "bad"}">{"PASS" if ov_ok else "FAIL"}</span></td>'
        f'<td class="muted">{_esc(", ".join(ov.get("scenes_loaded", [])[:5]) or "not loaded")}</td></tr>',
        _cov_row("Asset Families", rt.get("asset_families", {}), extra=f"threshold>={rt.get('asset_families', {}).get('threshold_pct', 95.0)}%"),
    ])

    unbound_rows = "\n".join(
        f"<tr><td class=\"mono\">{_esc(e.get('shader_hash'))}</td><td>{_esc(e.get('reason') or 'UNATTRIBUTED')}</td>"
        f"<td class=\"muted\">{_esc(', '.join(e.get('scene_ids', [])[:5]))}</td></tr>"
        for e in (unbound.get("entries") or [])
    ) or '<tr><td colspan="3" class="muted">Zero unbound shaders.</td></tr>'

    # Product FAIL rows
    fail_rows = "\n".join(
        f'<tr><td class="mono">{_esc(s.get("scene_id"))}</td>'
        f'<td><span class="pill bad">{_esc(s.get("fail_class") or "UNCLASSIFIED")}</span></td>'
        f'<td class="muted">{_esc(s.get("notes") or "")}</td>'
        f"<td>{_render_zip_link(s)}</td></tr>"
        for s in product_fails
    ) or '<tr><td colspan="4" class="muted">Zero product FAIL scenes.</td></tr>'

    # Visual diff gallery cards
    gallery_cards: List[str] = []
    for s in visual_issues:
        thumbs: List[str] = []
        for sp in (s.get("screenshot_paths") or [])[:2]:
            data_uri = _maybe_embed_image(str(sp), max_embed_bytes)
            if data_uri:
                thumbs.append(f'<img src="{data_uri}" alt="{_esc(Path(str(sp)).name)}"/>')
            else:
                href = _format_local_href(str(sp))
                thumbs.append(f'<div class="thumb-miss"><a href="{_esc(href)}">{_esc(Path(str(sp)).name)}</a></div>')
        thumb_html = "".join(thumbs) if thumbs else '<div class="thumb-miss muted">No screenshot path attached</div>'
        ssim_v = f"{float(s['dxvk_ssim']):.4f}" if isinstance(s.get("dxvk_ssim"), (int, float)) else "n/a"
        psnr_v = f"{float(s['dxvk_psnr']):.2f} dB" if isinstance(s.get("dxvk_psnr"), (int, float)) else "n/a"
        mp_v = f"{float(s['min_patch_ssim']):.4f}" if isinstance(s.get("min_patch_ssim"), (int, float)) else "n/a"
        gallery_cards.append(
            f'<div class="card">'
            f'<div class="card-head"><span class="mono">{_esc(s.get("scene_id"))}</span>'
            f'<span class="pill bad">{_esc(s.get("fail_class") or "LOW_SSIM")}</span></div>'
            f'<div class="thumbs">{thumb_html}</div>'
            f'<div class="metrics">SSIM: <b>{_esc(ssim_v)}</b> · PSNR: <b>{_esc(psnr_v)}</b> · min_patch: <b>{_esc(mp_v)}</b></div>'
            f'<div class="links">{_render_zip_link(s)}</div>'
            f"</div>"
        )
    gallery_html = "\n".join(gallery_cards) if gallery_cards else '<div class="muted">All evaluated frames met SSIM >= 0.985, PSNR >= 35.0 dB, and zero local bad patches.</div>'

    # Isolated NAV_FAIL & FLAKY tables
    nav_rows = "\n".join(
        f'<tr><td class="mono">{_esc(s.get("scene_id"))}</td>'
        f'<td class="muted">{_esc(s.get("notes") or "navigation timeout")}</td>'
        f"<td>{_render_zip_link(s)}</td></tr>"
        for s in nav_fails
    ) or '<tr><td colspan="3" class="muted">Zero NAV_FAIL scenes.</td></tr>'

    flaky_rows = "\n".join(
        f'<tr><td class="mono">{_esc(s.get("scene_id"))}</td>'
        f'<td class="muted">{_esc(s.get("notes") or "passed on single rerun")}</td>'
        f"<td>{_render_zip_link(s)}</td></tr>"
        for s in flakies
    ) or '<tr><td colspan="3" class="muted">Zero FLAKY scenes.</td></tr>'

    # Full scene table
    all_rows_list: List[str] = []
    for s in scenes:
        v = str(s.get("verdict") or "")
        pcls = "ok" if v == "PASS" else ("warn" if v in ("FLAKY", "NAV_FAIL") else "bad")
        ssim_s = f"{float(s['dxvk_ssim']):.4f}" if isinstance(s.get("dxvk_ssim"), (int, float)) else "—"
        psnr_s = f"{float(s['dxvk_psnr']):.2f}" if isinstance(s.get("dxvk_psnr"), (int, float)) else "—"
        rss_s = f"{float(s['rss_peak_mib']):.1f}" if isinstance(s.get("rss_peak_mib"), (int, float)) else "—"
        all_rows_list.append(
            f'<tr data-verdict="{_esc(v)}">'
            f'<td class="mono">{_esc(s.get("scene_id"))}</td>'
            f'<td><span class="pill {pcls}">{_esc(v)}</span></td>'
            f'<td>{_esc(s.get("fail_class") or "—")}</td>'
            f'<td>{_esc(s.get("stage_id") if s.get("stage_id") is not None else "—")}</td>'
            f'<td>{_esc(s.get("officer_id") if s.get("officer_id") is not None else "—")}</td>'
            f"<td>{_esc(ssim_s)}</td><td>{_esc(psnr_s)}</td><td>{_esc(rss_s)}</td>"
            f"<td>{_render_zip_link(s)}</td></tr>"
        )
    all_rows = "\n".join(all_rows_list)

    rss_slope_str = f"{cur['rss_slope_mib']:.3f} MiB/b" if cur["rss_slope_mib"] is not None else "n/a"
    rss_peak_str = f"{cur['rss_peak_mib']:.1f} MiB" if cur["rss_peak_mib"] is not None else "n/a"
    slope_ok = cur["rss_slope_mib"] is None or cur["rss_slope_mib"] <= RSS_SLOPE_THRESHOLD_MIB
    peak_ok = cur["rss_peak_mib"] is None or cur["rss_peak_mib"] <= RSS_PEAK_THRESHOLD_MIB

    gen_ts = datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M:%SZ")
    run_id = str(matrix.get("run_id") or ledger.get("run_id") or "nightly")
    blocking_html = ""
    if ledger.get("blocking_reasons"):
        items = "".join(f"<li>{_esc(r)}</li>" for r in ledger["blocking_reasons"])
        blocking_html = f'<section class="alert"><h3>Blocking Coverage Reasons</h3><ul>{items}</ul></section>'

    doc = f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8"/>
<meta name="viewport" content="width=device-width,initial-scale=1"/>
<title>DW8 Y700 Phase C Nightly Report — {_esc(run_id)}</title>
<style>
  :root{{--bg:#0f1419;--panel:#171f27;--line:#26323e;--fg:#e6edf3;--muted:#8b9bb0;--ok:#2ecc71;--bad:#ff5d5d;--warn:#f5a623;--accent:#4da3ff;}}
  *{{box-sizing:border-box;}}
  body{{margin:0;padding:24px;font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;background:var(--bg);color:var(--fg);line-height:1.45;}}
  header{{display:flex;justify-content:space-between;align-items:center;border-bottom:1px solid var(--line);padding-bottom:14px;margin-bottom:20px;gap:12px;flex-wrap:wrap;}}
  h1{{margin:0;font-size:22px;}} h2{{margin:26px 0 10px;font-size:17px;border-left:3px solid var(--accent);padding-left:10px;}}
  .sub{{color:var(--muted);font-size:13px;}}
  .badge{{padding:6px 14px;border-radius:999px;font-weight:700;font-size:13px;}}
  .badge.ok{{background:rgba(46,204,113,.18);color:var(--ok);border:1px solid var(--ok);}}
  .badge.bad{{background:rgba(255,93,93,.18);color:var(--bad);border:1px solid var(--bad);}}
  .kpi-grid{{display:grid;grid-template-columns:repeat(auto-fit,minmax(160px,1fr));gap:12px;margin-bottom:18px;}}
  .kpi{{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:12px 14px;}}
  .kpi .k{{font-size:11px;text-transform:uppercase;color:var(--muted);letter-spacing:.04em;}}
  .kpi .v{{font-size:20px;font-weight:700;margin-top:4px;}}
  .ok{{color:var(--ok);}} .bad{{color:var(--bad);}} .warn{{color:var(--warn);}} .muted{{color:var(--muted);}}
  .mono{{font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;font-size:12px;}}
  table{{width:100%;border-collapse:collapse;background:var(--panel);border:1px solid var(--line);border-radius:8px;overflow:hidden;font-size:13px;}}
  th,td{{padding:8px 10px;border-bottom:1px solid var(--line);text-align:left;vertical-align:top;}}
  th{{background:#1c2631;font-size:11px;text-transform:uppercase;color:var(--muted);}}
  a{{color:var(--accent);text-decoration:none;}} a:hover{{text-decoration:underline;}}
  .pill{{display:inline-block;padding:2px 8px;border-radius:999px;font-size:11px;font-weight:600;border:1px solid currentColor;}}
  .pill.ok{{background:rgba(46,204,113,.12);}} .pill.bad{{background:rgba(255,93,93,.12);}} .pill.warn{{background:rgba(245,166,35,.12);}}
  .gallery{{display:grid;grid-template-columns:repeat(auto-fill,minmax(290px,1fr));gap:14px;}}
  .card{{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:12px;}}
  .card-head{{display:flex;justify-content:space-between;align-items:center;gap:8px;margin-bottom:8px;}}
  .thumbs{{display:flex;gap:8px;flex-wrap:wrap;margin-bottom:8px;}}
  .thumbs img{{max-width:100%;max-height:160px;border-radius:4px;border:1px solid var(--line);}}
  .thumb-miss{{padding:12px;background:#10161d;border:1px dashed var(--line);border-radius:4px;font-size:12px;}}
  .metrics{{font-size:12px;margin-bottom:6px;}} .links{{font-size:12px;}}
  .alert{{background:rgba(255,93,93,.1);border:1px solid var(--bad);border-radius:8px;padding:10px 16px;margin-bottom:16px;}}
  .filters{{margin:8px 0 10px;display:flex;gap:8px;flex-wrap:wrap;}}
  .filters button{{background:var(--panel);color:var(--fg);border:1px solid var(--line);padding:5px 12px;border-radius:6px;cursor:pointer;font-size:12px;}}
  .filters button.active{{border-color:var(--accent);color:var(--accent);}}
  footer{{margin-top:28px;color:var(--muted);font-size:12px;border-top:1px solid var(--line);padding-top:10px;}}
</style>
</head>
<body>
<header>
  <div>
    <h1>DW8 Y700 Phase C Nightly Report</h1>
    <div class="sub">Run ID: <span class="mono">{_esc(run_id)}</span> · Generated: {_esc(gen_ts)} · Self-contained (zero external assets)</div>
  </div>
  <span class="badge {'ok' if overall_ok else 'bad'}">{'PASS' if overall_ok else 'FAIL'}</span>
</header>

{blocking_html}

<div class="kpi-grid">
  <div class="kpi"><div class="k">Scenes (P/F/N/X)</div><div class="v"><span class="ok">{n_pass}</span> / <span class="warn">{n_flaky}</span> / <span class="warn">{n_nav}</span> / <span class="bad">{n_fail}</span></div></div>
  <div class="kpi"><div class="k">Wall Clock</div><div class="v">{_esc(_fmt_duration(matrix.get("wall_clock_s")))}</div></div>
  <div class="kpi"><div class="k">Wave 2 PSO Misses</div><div class="v {'ok' if w2_miss in (0, None) else 'bad'}">{_esc(w2_miss if w2_miss is not None else 'n/a')}</div></div>
  <div class="kpi"><div class="k">VVL VUID / sim_viol</div><div class="v {'ok' if (max_vuid in (0, None) and max_viol in (0, None)) else 'bad'}">{_esc(max_vuid if max_vuid is not None else 'n/a')} / {_esc(max_viol if max_viol is not None else 'n/a')}</div></div>
  <div class="kpi"><div class="k">10-Battle RSS Slope</div><div class="v {'ok' if slope_ok else 'bad'}">{_esc(rss_slope_str)}</div></div>
  <div class="kpi"><div class="k">Peak RSS</div><div class="v {'ok' if peak_ok else 'bad'}">{_esc(rss_peak_str)}</div></div>
</div>

<h2>Coverage Ledger (dw8-coverage-ledger/v1)</h2>
<table>
  <thead><tr><th>Dimension</th><th>Covered / Total</th><th>Pct</th><th>Status</th><th>Details / Missing</th></tr></thead>
  <tbody>{cov_rows}</tbody>
</table>

<h2>Unbound Shader Attribution ({int(unbound.get('count', 0))})</h2>
<table>
  <thead><tr><th>Shader Hash</th><th>Attribution Reason</th><th>Scenes</th></tr></thead>
  <tbody>{unbound_rows}</tbody>
</table>

<h2>Regression Comparison vs Baseline</h2>
<table>
  <thead><tr><th>Metric</th><th>Baseline</th><th>Current</th><th>Delta</th><th>Status</th></tr></thead>
  <tbody>{_render_regression_rows(cur, baseline)}</tbody>
</table>

<h2>Product Failures ({len(product_fails)})</h2>
<table>
  <thead><tr><th>Scene ID</th><th>Fail Class</th><th>Notes</th><th>Diagnostics</th></tr></thead>
  <tbody>{fail_rows}</tbody>
</table>

<h2>Visual Diff Gallery (SSIM &lt; {SSIM_THRESHOLD}, PSNR &lt; {PSNR_THRESHOLD_DB} dB, or Bad Patch: {len(visual_issues)})</h2>
<div class="gallery">{gallery_html}</div>

<h2>Isolated NAV_FAIL ({len(nav_fails)}) — Excluded from Product Bugs</h2>
<table>
  <thead><tr><th>Scene ID</th><th>Notes</th><th>Diagnostics</th></tr></thead>
  <tbody>{nav_rows}</tbody>
</table>

<h2>Isolated FLAKY ({len(flakies)}) — Passed on Single Rerun</h2>
<table>
  <thead><tr><th>Scene ID</th><th>Notes</th><th>Diagnostics</th></tr></thead>
  <tbody>{flaky_rows}</tbody>
</table>

<h2>All Scenes ({len(scenes)})</h2>
<div class="filters" id="sceneFilters">
  <button data-f="ALL" class="active">All ({len(scenes)})</button>
  <button data-f="PASS">PASS ({n_pass})</button>
  <button data-f="FAIL">FAIL ({n_fail})</button>
  <button data-f="NAV_FAIL">NAV_FAIL ({n_nav})</button>
  <button data-f="FLAKY">FLAKY ({n_flaky})</button>
</div>
<table id="sceneTable">
  <thead><tr><th>Scene ID</th><th>Verdict</th><th>Fail Class</th><th>Stage</th><th>Officer</th><th>SSIM</th><th>PSNR</th><th>RSS (MiB)</th><th>Diagnostics</th></tr></thead>
  <tbody>{all_rows}</tbody>
</table>

<footer>DW8 Y700 Gen 5 (TB323FU) Phase C M3.11 Nightly Report · Inline CSS/JS · Zero External Links</footer>
<script>
(function(){{
  var bar = document.getElementById('sceneFilters');
  if(!bar) return;
  bar.addEventListener('click', function(ev){{
    var btn = ev.target;
    if(!btn || btn.tagName !== 'BUTTON') return;
    var f = btn.getAttribute('data-f');
    Array.prototype.forEach.call(bar.querySelectorAll('button'), function(b){{ b.classList.toggle('active', b === btn); }});
    var rows = document.querySelectorAll('#sceneTable tbody tr');
    Array.prototype.forEach.call(rows, function(r){{
      r.style.display = (f === 'ALL' || r.getAttribute('data-verdict') === f) ? '' : 'none';
    }});
  }});
}})();
</script>
</body>
</html>
"""
    return doc


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Generate self-contained zero-external-link nightly_report.html.")
    ap.add_argument("--verify-only", default="", help="Only verify an existing HTML file is zero-external-link")
    ap.add_argument("--matrix-results", default="", help="Path to bot matrix results JSON (dw8-bot-matrix-results/v1)")
    ap.add_argument("--coverage-ledger", default="", help="Path to coverage_ledger.json (dw8-coverage-ledger/v1)")
    ap.add_argument("--baseline", default="", help="Optional baseline metrics JSON for regression table")
    ap.add_argument("--out", default="", help="Output HTML path (e.g. nightly_report.html)")
    ap.add_argument("--max-embed-bytes", type=int, default=DEFAULT_MAX_EMBED_BYTES)
    args = ap.parse_args(argv)

    if args.verify_only:
        vp = Path(args.verify_only)
        if not vp.is_file():
            print(f"[nightly_report] missing file: {vp}", file=sys.stderr)
            return 2
        viols = verify_html_self_contained(vp.read_text(encoding="utf-8", errors="replace"))
        if viols:
            print(f"[nightly_report] SELF-CONTAINMENT FAIL ({len(viols)}): {viols[:10]}", file=sys.stderr)
            return 1
        print(f"[nightly_report] SELF-CONTAINMENT PASS (0 external links): {vp}")
        return 0

    if not args.matrix_results or not args.coverage_ledger or not args.out:
        ap.error("--matrix-results, --coverage-ledger, and --out are required unless --verify-only is used")

    matrix = json.loads(Path(args.matrix_results).read_text(encoding="utf-8"))
    ledger = json.loads(Path(args.coverage_ledger).read_text(encoding="utf-8"))
    baseline = json.loads(Path(args.baseline).read_text(encoding="utf-8")) if args.baseline else None

    html_doc = build_nightly_report_html(matrix, ledger, baseline=baseline, max_embed_bytes=args.max_embed_bytes)
    viols = verify_html_self_contained(html_doc)
    if viols:
        print(f"[nightly_report] REFUSING TO WRITE: external link violation(s): {viols}", file=sys.stderr)
        return 1

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(html_doc, encoding="utf-8")
    print(f"[nightly_report] WROTE {out_path} ({len(html_doc.encode('utf-8'))} B, external_links=0)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
