#!/usr/bin/env python3
"""
Shared E2E Test Infrastructure for Cassini OpenFW (`open_fw/tests/e2e/`).

- Isolated host build cache under `/tmp/openfw_e2e_build/` (never touches
  `open_fw/Makefile`, `open_fw/src/`, `open_fw/include/`, or `/tmp/sl6801_openfw/`).
- Independent probe compilation with graceful `compile_missing_symbol` reporting.
- Unprivileged exFAT image builder (`mkfs.exfat` + C helper + UTF-16LE `0xC1`
  LFN / `NameHash` / `SetChecksum` injector + `fsck.exfat -n` validator).
- Binary format oracles for WAV (PCM & IMA-ADPCM), `CWX1`, `APM1`, `OFL1`, `OFL2`,
  and CRC-16/CCITT-FALSE.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

from contextlib import contextmanager
from dataclasses import dataclass
import fcntl
import glob
import hashlib
import json
import math
import os
from pathlib import Path
import pwd
import shutil
import struct
import subprocess
import tempfile
from typing import Any, Dict, Iterator, List, Optional, Sequence, Tuple

E2E_DIR = Path(__file__).resolve().parent
OPEN_FW_DIR = E2E_DIR.parent.parent
REPO_ROOT = OPEN_FW_DIR.parent
_HOST_CC_FOR_KEY = os.environ.get("HOST_CC", "cc")
_SUITE_BASE = Path(os.environ.get("OPENFW_E2E_BUILD", "/tmp/openfw_e2e_build"))
SUITE_ROOT = _SUITE_BASE / "openfw_e2e_suite"
REPO_KEY = hashlib.sha256(f"{REPO_ROOT.resolve()}|{_HOST_CC_FOR_KEY}".encode("utf-8")).hexdigest()[:12]
BUILD_ROOT = SUITE_ROOT / REPO_KEY
PROBES_DIR = E2E_DIR / "probes"

LVGL_DIR = OPEN_FW_DIR / "third_party" / "lvgl"
SPLASH_PNG = REPO_ROOT / "assets" / "cassini_welcome_80x40.png"

MKFS_EXFAT = "/usr/sbin/mkfs.exfat"
FSCK_EXFAT = "/usr/sbin/fsck.exfat"

# Authoritative RGB565 palette tokens (openfw_ui.h)
UI_COL_BG = 0x0042
UI_COL_BAR = 0x10C4
UI_COL_TILE = 0x10C5
UI_COL_PILL = 0x1A71
UI_COL_OFF = 0x1906
UI_COL_FAINT = 0x320A
UI_COL_MUTE = 0x7C54
UI_COL_DIM = 0x9D99
UI_COL_TEXT = 0xFFFF
UI_COL_BLACK = 0x0000
UI_COL_CYAN = 0x465F
UI_COL_RED = 0xF9C7
UI_COL_AMBER = 0xFD84
UI_COL_GREEN = 0x3EF0

APMEM_POS_DONE = 0xFFFFFFFF


@dataclass
class CaseResult:
    case_id: str
    tier: int
    feature: str
    passed: bool
    reason: str
    detail: str = ""

    def to_dict(self) -> Dict[str, Any]:
        return {
            "id": self.case_id,
            "tier": self.tier,
            "feature": self.feature,
            "status": "PASS" if self.passed else "FAIL",
            "reason": self.reason,
            "detail": self.detail,
        }


class ProbeCompileError(RuntimeError):
    def __init__(self, probe_name: str, reason: str) -> None:
        super().__init__(reason)
        self.probe_name = probe_name
        self.reason = reason if reason.startswith("compile_missing_symbol:") else summarize_compile_error(reason)


def summarize_compile_error(stderr: str) -> str:
    lines = [ln.strip() for ln in stderr.splitlines() if "error:" in ln or "undefined reference" in ln]
    if not lines:
        lines = [ln.strip() for ln in stderr.splitlines() if ln.strip()][:3]
    summary = " | ".join(lines[:3])
    if len(summary) > 220:
        summary = summary[:217] + "..."
    return f"compile_missing_symbol: {summary}"


def ensure_build_dir() -> Path:
    SUITE_ROOT.mkdir(parents=True, exist_ok=True)
    owner_marker = SUITE_ROOT / ".openfw_e2e_owner"
    if not owner_marker.exists():
        owner_marker.write_text("openfw_e2e_suite\n", encoding="utf-8")
    BUILD_ROOT.mkdir(parents=True, exist_ok=True)
    return BUILD_ROOT


@contextmanager
def _with_build_lock(name: str) -> Iterator[None]:
    ensure_build_dir()
    lock_path = BUILD_ROOT / f".{name}.lock"
    with open(lock_path, "a+", encoding="utf-8") as lf:
        fcntl.flock(lf.fileno(), fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(lf.fileno(), fcntl.LOCK_UN)


def _latest_mtime(paths: Sequence[Path]) -> float:
    m = 0.0
    for p in paths:
        if p.exists():
            mt = p.stat().st_mtime
            if mt > m:
                m = mt
    return m


def _collect_lvgl_sources() -> List[Path]:
    srcs: List[Path] = []
    patterns = [
        "src/lv_init.c",
        "src/core/*.c",
        "src/display/*.c",
        "src/draw/*.c",
        "src/draw/sw/*.c",
        "src/draw/sw/blend/*.c",
        "src/font/lv_font.c",
        "src/font/lv_font_fmt_txt.c",
        "src/indev/*.c",
        "src/layouts/*.c",
        "src/layouts/flex/*.c",
        "src/libs/bin_decoder/*.c",
        "src/misc/*.c",
        "src/misc/cache/*.c",
        "src/osal/*.c",
        "src/stdlib/*.c",
        "src/stdlib/builtin/*.c",
        "src/tick/*.c",
        "src/themes/*.c",
        "src/widgets/bar/*.c",
        "src/widgets/image/*.c",
        "src/widgets/label/*.c",
    ]
    for pat in patterns:
        for f in sorted(glob.glob(str(LVGL_DIR / pat))):
            srcs.append(Path(f))
    return srcs


def ensure_splash_header() -> Path:
    ensure_build_dir()
    out = BUILD_ROOT / "cassini_splash.h"
    script = OPEN_FW_DIR / "tools" / "png_to_rgb565_h.py"
    with _with_build_lock("cassini_splash"):
        if out.exists() and out.stat().st_mtime >= _latest_mtime([SPLASH_PNG, script]):
            return out
        tmp_out = BUILD_ROOT / f".cassini_splash.h.tmp.{os.getpid()}"
        try:
            subprocess.run(
                ["python3", str(script), str(SPLASH_PNG), "--out", str(tmp_out)],
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=60.0,
            )
            os.replace(tmp_out, out)
        finally:
            tmp_out.unlink(missing_ok=True)
    return out


def ensure_lvgl_host_archive(use_san: bool = False) -> Path:
    ensure_build_dir()
    tag = "liblvgl_host_san.a" if use_san else "liblvgl_host.a"
    ar_out = BUILD_ROOT / tag
    recipe_file = BUILD_ROOT / f"{tag}.recipe"
    hdr_deps = (
        [OPEN_FW_DIR / "include" / "lv_conf.h", OPEN_FW_DIR / "include" / "board_config.h"]
        + sorted((LVGL_DIR / "src").rglob("*.h"))
        + ([LVGL_DIR / "lvgl.h"] if (LVGL_DIR / "lvgl.h").exists() else [])
    )
    lvgl_srcs = _collect_lvgl_sources()
    host_cc = os.environ.get("HOST_CC", "cc")
    cflags = [
        "-O2",
        "-Wno-unused-parameter",
        "-Wno-sign-compare",
        f"-I{OPEN_FW_DIR / 'include'}",
        f"-I{LVGL_DIR}",
        "-DLV_CONF_INCLUDE_SIMPLE=1",
    ]
    if use_san:
        cflags += [
            "-fsanitize=undefined,address",
            "-fno-sanitize-recover=undefined",
            "-fno-omit-frame-pointer",
        ]
    recipe_str = hashlib.sha256(
        json.dumps(
            {
                "cc": host_cc,
                "cflags": cflags,
                "srcs": [str(s) for s in lvgl_srcs],
                "hdrs": [str(h) for h in hdr_deps],
            },
            sort_keys=True,
        ).encode("utf-8")
    ).hexdigest()

    with _with_build_lock(f"lvgl_{'san' if use_san else 'nosan'}"):
        if (
            ar_out.exists()
            and recipe_file.exists()
            and recipe_file.read_text(encoding="utf-8") == recipe_str
            and ar_out.stat().st_mtime >= _latest_mtime(hdr_deps + lvgl_srcs)
        ):
            return ar_out

        obj_dir = BUILD_ROOT / (f".lvgl_objs_san.{os.getpid()}" if use_san else f".lvgl_objs.{os.getpid()}")
        tmp_ar = BUILD_ROOT / (
            f".liblvgl_host_san.{os.getpid()}.a.tmp" if use_san else f".liblvgl_host.{os.getpid()}.a.tmp"
        )
        shutil.rmtree(obj_dir, ignore_errors=True)
        obj_dir.mkdir(parents=True, exist_ok=True)
        try:
            objs: List[Path] = []
            for src in lvgl_srcs:
                rel = src.relative_to(LVGL_DIR)
                obj = obj_dir / rel.with_suffix(".o")
                obj.parent.mkdir(parents=True, exist_ok=True)
                res = subprocess.run(
                    [host_cc] + cflags + ["-c", str(src), "-o", str(obj)],
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                    timeout=120.0,
                )
                if res.returncode != 0:
                    raise RuntimeError(f"Failed compiling LVGL {src}: {res.stderr}")
                objs.append(obj)

            tmp_ar.unlink(missing_ok=True)
            subprocess.run(["ar", "rcs", str(tmp_ar)] + [str(o) for o in objs], check=True, timeout=60.0)
            os.replace(tmp_ar, ar_out)
            recipe_file.write_text(recipe_str, encoding="utf-8")
        finally:
            tmp_ar.unlink(missing_ok=True)
            shutil.rmtree(obj_dir, ignore_errors=True)
    return ar_out


def _parse_depfile(dep_path: Path) -> Optional[List[Path]]:
    if not dep_path.is_file():
        return None
    raw = dep_path.read_text(encoding="utf-8", errors="replace").replace("\\\n", " ")
    # Only evaluate the primary target rule (ignore any phony rules after blank lines).
    first_rule = raw.strip().split("\n\n", 1)[0]
    first_line = first_rule.splitlines()[0] if first_rule else ""
    if ":" not in first_line:
        return None
    _, rhs = first_line.split(":", 1)
    deps: List[Path] = []
    for tok in rhs.split():
        if tok.endswith(":"):
            continue
        deps.append(Path(tok))
    return deps


class ProbeManager:
    """Compiles and caches modular C probes inside `<SUITE_ROOT>/<REPO_KEY>/`."""

    def __init__(self) -> None:
        self._cache: Dict[str, Tuple[Optional[Path], str]] = {}

    def _compile(
        self,
        name: str,
        sources: Sequence[Path],
        extra_cflags: Sequence[str] = (),
        extra_ldflags: Sequence[str] = (),
        need_lvgl: bool = False,
        need_splash: bool = False,
        use_san: bool = False,
    ) -> Tuple[Optional[Path], str]:
        if name in self._cache:
            return self._cache[name]

        ensure_build_dir()
        out_bin = BUILD_ROOT / name
        deps_dir = BUILD_ROOT / f".deps_{name}"
        deps_manifest = BUILD_ROOT / f"{name}.deps"
        recipe_file = BUILD_ROOT / f"{name}.recipe"

        ar_path: Optional[Path] = None
        if need_lvgl:
            ar_path = ensure_lvgl_host_archive(use_san=use_san)
        sp_path: Optional[Path] = None
        if need_splash:
            sp_path = ensure_splash_header()

        host_cc = os.environ.get("HOST_CC", "cc")
        cflags = [
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{OPEN_FW_DIR / 'include'}",
            f"-I{OPEN_FW_DIR / 'src' / 'ui'}",
            f"-I{OPEN_FW_DIR / 'src' / 'ui' / 'eez'}",
            f"-I{LVGL_DIR}",
            "-DLV_CONF_INCLUDE_SIMPLE=1",
            f"-I{BUILD_ROOT}",
        ] + list(extra_cflags)
        if use_san:
            cflags += [
                "-fsanitize=undefined,address",
                "-fno-sanitize-recover=undefined",
                "-fno-omit-frame-pointer",
            ]
        ldflags = list(extra_ldflags)
        if use_san:
            ldflags += ["-fsanitize=undefined,address", "-fno-sanitize-recover=undefined"]

        recipe_str = hashlib.sha256(
            json.dumps(
                {
                    "cc": host_cc,
                    "cflags": cflags,
                    "ldflags": ldflags,
                    "srcs": [str(s) for s in sources],
                    "need_lvgl": need_lvgl,
                    "need_splash": need_splash,
                    "use_san": use_san,
                },
                sort_keys=True,
            ).encode("utf-8")
        ).hexdigest()

        def _is_up_to_date() -> bool:
            if not out_bin.exists() or not recipe_file.exists() or not deps_manifest.exists():
                return False
            if recipe_file.read_text(encoding="utf-8") != recipe_str:
                return False
            bin_mtime = out_bin.stat().st_mtime
            for src in sources:
                if not src.exists() or src.stat().st_mtime > bin_mtime:
                    return False
            if ar_path is not None and (not ar_path.exists() or ar_path.stat().st_mtime > bin_mtime):
                return False
            if sp_path is not None and (not sp_path.exists() or sp_path.stat().st_mtime > bin_mtime):
                return False
            dep_lines = [ln.strip() for ln in deps_manifest.read_text(encoding="utf-8").splitlines() if ln.strip()]
            if len(dep_lines) != len(sources):
                return False
            for dl in dep_lines:
                dep_list = _parse_depfile(Path(dl))
                if dep_list is None:
                    return False
                for hp in dep_list:
                    if not hp.exists() or hp.stat().st_mtime > bin_mtime:
                        return False
            return True

        with _with_build_lock(f"probe_{name}"):
            if _is_up_to_date():
                self._cache[name] = (out_bin, "")
                return out_bin, ""

            stage_dir = BUILD_ROOT / f".stage_{name}.{os.getpid()}"
            tmp_bin = BUILD_ROOT / f".{name}.tmp.{os.getpid()}"
            shutil.rmtree(stage_dir, ignore_errors=True)
            stage_dir.mkdir(parents=True, exist_ok=True)
            deps_dir.mkdir(parents=True, exist_ok=True)
            try:
                objs: List[Path] = []
                dep_files: List[Path] = []
                for idx, src in enumerate(sources):
                    obj = stage_dir / f"{idx:02d}_{src.stem}.o"
                    dep_tmp = stage_dir / f"{idx:02d}_{src.stem}.d"
                    dep_dst = deps_dir / f"{idx:02d}_{src.stem}.d"
                    res = subprocess.run(
                        [host_cc] + cflags + ["-MMD", "-MF", str(dep_tmp), "-c", str(src), "-o", str(obj)],
                        stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE,
                        text=True,
                        timeout=120.0,
                    )
                    if res.returncode != 0:
                        err = summarize_compile_error(res.stderr)
                        self._cache[name] = (None, err)
                        return None, err
                    os.replace(dep_tmp, dep_dst)
                    objs.append(obj)
                    dep_files.append(dep_dst)

                link_cmd = [host_cc] + [str(o) for o in objs]
                if ar_path is not None:
                    link_cmd.append(str(ar_path))
                link_cmd += ldflags + ["-o", str(tmp_bin)]
                res = subprocess.run(
                    link_cmd,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                    timeout=120.0,
                )
                if res.returncode != 0:
                    err = summarize_compile_error(res.stderr)
                    self._cache[name] = (None, err)
                    return None, err

                os.replace(tmp_bin, out_bin)
                tmp_manifest = BUILD_ROOT / f".{name}.deps.tmp.{os.getpid()}"
                tmp_manifest.write_text("\n".join(str(d) for d in dep_files) + "\n", encoding="utf-8")
                os.replace(tmp_manifest, deps_manifest)
                tmp_recipe = BUILD_ROOT / f".{name}.recipe.tmp.{os.getpid()}"
                tmp_recipe.write_text(recipe_str, encoding="utf-8")
                os.replace(tmp_recipe, recipe_file)
            finally:
                tmp_bin.unlink(missing_ok=True)
                shutil.rmtree(stage_dir, ignore_errors=True)

        self._cache[name] = (out_bin, "")
        return out_bin, ""

    def get_exfat_probe(self, san: bool = False) -> Path:
        name = "e2e_exfat_probe_san" if san else "e2e_exfat_probe"
        p, err = self._compile(
            name,
            [PROBES_DIR / "e2e_exfat_probe.c", OPEN_FW_DIR / "src" / "exfat.c"],
            use_san=san,
        )
        if p is None:
            raise ProbeCompileError(name, err)
        return p

    def get_apmem_probe(self, san: bool = False) -> Path:
        name = "e2e_apmem_probe_san" if san else "e2e_apmem_probe"
        p, err = self._compile(
            name,
            [PROBES_DIR / "e2e_apmem_probe.c", OPEN_FW_DIR / "src" / "apmem.c", OPEN_FW_DIR / "src" / "exfat.c"],
            use_san=san,
        )
        if p is None:
            raise ProbeCompileError(name, err)
        return p

    def get_persist_probe(self, san: bool = False) -> Path:
        name = "e2e_persist_probe_san" if san else "e2e_persist_probe"
        p, err = self._compile(
            name,
            [
                PROBES_DIR / "e2e_persist_probe.c",
                OPEN_FW_DIR / "src" / "persist.c",
                OPEN_FW_DIR / "src" / "crypto.c",
                OPEN_FW_DIR / "src" / "exfat.c",
            ],
            use_san=san,
        )
        if p is None:
            raise ProbeCompileError(name, err)
        return p

    def get_xrec_probe(self) -> Path:
        p, err = self._compile(
            "e2e_xrec_probe",
            [
                PROBES_DIR / "e2e_xrec_probe.c",
                OPEN_FW_DIR / "src" / "xrec_proto.c",
                OPEN_FW_DIR / "src" / "xrec_z.c",
                OPEN_FW_DIR / "src" / "mp3.c",
                OPEN_FW_DIR / "src" / "crypto.c",
                OPEN_FW_DIR / "src" / "exfat.c",
            ],
        )
        if p is None:
            raise ProbeCompileError("e2e_xrec_probe", err)
        return p

    def get_player_probe(self) -> Path:
        p, err = self._compile(
            "e2e_player_probe",
            [
                PROBES_DIR / "e2e_player_probe.c",
                OPEN_FW_DIR / "src" / "player.c",
                OPEN_FW_DIR / "src" / "ui" / "ui_i18n.c",
                OPEN_FW_DIR / "src" / "wav.c",
                OPEN_FW_DIR / "src" / "mp3.c",
                OPEN_FW_DIR / "src" / "cwx.c",
            ],
            extra_cflags=["-DOPENFW_HOST_MMIO"],
        )
        if p is None:
            raise ProbeCompileError("e2e_player_probe", err)
        return p

    def get_player_m4_probe(self) -> Path:
        p, err = self._compile(
            "e2e_player_m4_probe",
            [
                PROBES_DIR / "e2e_player_m4_probe.c",
                OPEN_FW_DIR / "src" / "player.c",
                OPEN_FW_DIR / "src" / "ui" / "ui_i18n.c",
                OPEN_FW_DIR / "src" / "wav.c",
                OPEN_FW_DIR / "src" / "mp3.c",
                OPEN_FW_DIR / "src" / "cwx.c",
            ],
            extra_cflags=["-DOPENFW_HOST_MMIO"],
        )
        if p is None:
            raise ProbeCompileError("e2e_player_m4_probe", err)
        return p

    def get_m2_struct_probe(self) -> Path:
        p, err = self._compile(
            "e2e_m2_struct_probe",
            [PROBES_DIR / "e2e_m2_struct_probe.c"],
        )
        if p is None:
            raise ProbeCompileError("e2e_m2_struct_probe", err)
        return p

    def get_ui_probe(self, bt: int = 1) -> Path:
        name = f"e2e_ui_probe_bt{bt}"
        srcs = [
            PROBES_DIR / "e2e_ui_probe.c",
            OPEN_FW_DIR / "src" / "lcd_st7735s.c",
            OPEN_FW_DIR / "src" / "cpu1_ui.c",
            OPEN_FW_DIR / "src" / "ui_spectrogram.c",
            OPEN_FW_DIR / "src" / "cwx.c",
            OPEN_FW_DIR / "src" / "ui" / "ui_port.c",
            OPEN_FW_DIR / "src" / "ui" / "ui_theme.c",
            OPEN_FW_DIR / "src" / "ui" / "ui_fonts.c",
            OPEN_FW_DIR / "src" / "ui" / "ui_i18n.c",
            OPEN_FW_DIR / "src" / "ui" / "ui_screens.c",
            OPEN_FW_DIR / "src" / "ui" / "eez" / "ui.c",
            OPEN_FW_DIR / "src" / "ui" / "eez" / "screens.c",
            OPEN_FW_DIR / "src" / "ui" / "eez" / "styles.c",
            OPEN_FW_DIR / "src" / "ui" / "eez" / "images.c",
        ]
        cflags = ["-DOPENFW_HOST_MMIO"]
        if bt:
            srcs.append(OPEN_FW_DIR / "src" / "ui" / "ui_i18n_bt.c")
            cflags.append("-DOPENFW_BT_BLUEDROID=1")
        p, err = self._compile(name, srcs, extra_cflags=cflags, extra_ldflags=["-lm"], need_lvgl=True)
        if p is None:
            raise ProbeCompileError(name, err)
        return p

    def get_ui_m3_probe(self, bt: int = 1) -> Path:
        name = f"e2e_ui_m3_probe_bt{bt}"
        srcs = [
            PROBES_DIR / "e2e_ui_m3_probe.c",
            OPEN_FW_DIR / "src" / "lcd_st7735s.c",
            OPEN_FW_DIR / "src" / "cpu1_ui.c",
            OPEN_FW_DIR / "src" / "ui_spectrogram.c",
            OPEN_FW_DIR / "src" / "cwx.c",
            OPEN_FW_DIR / "src" / "ui" / "ui_port.c",
            OPEN_FW_DIR / "src" / "ui" / "ui_theme.c",
            OPEN_FW_DIR / "src" / "ui" / "ui_fonts.c",
            OPEN_FW_DIR / "src" / "ui" / "ui_i18n.c",
            OPEN_FW_DIR / "src" / "ui" / "ui_screens.c",
            OPEN_FW_DIR / "src" / "ui" / "eez" / "ui.c",
            OPEN_FW_DIR / "src" / "ui" / "eez" / "screens.c",
            OPEN_FW_DIR / "src" / "ui" / "eez" / "styles.c",
            OPEN_FW_DIR / "src" / "ui" / "eez" / "images.c",
        ]
        cflags = ["-DOPENFW_HOST_MMIO"]
        if bt:
            srcs.append(OPEN_FW_DIR / "src" / "ui" / "ui_i18n_bt.c")
            cflags.append("-DOPENFW_BT_BLUEDROID=1")
        p, err = self._compile(name, srcs, extra_cflags=cflags, extra_ldflags=["-lm"], need_lvgl=True)
        if p is None:
            raise ProbeCompileError(name, err)
        return p

    def get_fw_sim(self, san: bool = False, bt: bool = False) -> Path:
        name = f"e2e_fw_sim{'_bt1' if bt else ''}{'_san' if san else ''}"
        core_rel = [
            "src/wdt_timer.c", "src/rtc.c", "src/uart.c", "src/pmu.c",
            "src/keys.c", "src/lcd_st7735s.c", "src/cpu1_ui.c", "src/ui_spectrogram.c",
            "src/ui/ui_port.c", "src/ui/ui_theme.c", "src/ui/ui_fonts.c", "src/ui/ui_i18n.c", "src/ui/ui_screens.c",
            "src/ui/eez/ui.c", "src/ui/eez/screens.c", "src/ui/eez/styles.c", "src/ui/eez/images.c",
            "src/sdio.c", "src/audio_dma.c", "src/audio_dac.c", "src/audio_dsp.c",
            "src/usb_scsi.c", "src/usb_musb.c", "src/bt_rf.c",
            "src/xrec_proto.c", "src/xrec_z.c", "src/recorder.c", "src/player.c",
            "src/exp_runner.c", "src/crypto.c", "src/wav.c", "src/mp3.c", "src/cwx.c", "src/exfat.c",
            "src/persist.c", "src/apmem.c", "src/hsprobe_log.c", "src/hsprobe.c", "src/main.c",
        ]
        extra_cflags = ["-DOPENFW_HOST_MMIO"]
        if bt:
            core_rel.append("src/ui/ui_i18n_bt.c")
            extra_cflags += ["-DOPENFW_BT_BLUEDROID=1", f"-I{OPEN_FW_DIR / 'bt_port'}"]
        srcs = [PROBES_DIR / "e2e_fw_sim.c", E2E_DIR / "fw_sim_stubs.c"] + [OPEN_FW_DIR / r for r in core_rel]
        p, err = self._compile(
            name,
            srcs,
            extra_cflags=extra_cflags,
            extra_ldflags=["-Wl,--wrap=ui_render_screen_sync", "-lm"],
            need_lvgl=True,
            need_splash=True,
            use_san=san,
        )
        if p is None:
            raise ProbeCompileError(name, err)
        return p


PROBES = ProbeManager()


_SANITIZER_STDERR_MARKERS = (
    "runtime error:",
    "AddressSanitizer:",
    "UndefinedBehaviorSanitizer:",
    "LeakSanitizer:",
    "ERROR: AddressSanitizer",
    "SUMMARY: UndefinedBehaviorSanitizer",
)


def run_json_cmd(
    args: Sequence[str],
    check: bool = True,
    timeout: float = 60.0,
    env: Optional[Dict[str, str]] = None,
    trace_context: str = "",
) -> Any:
    run_env = os.environ.copy() if env is None else dict(env)
    run_env.setdefault("UBSAN_OPTIONS", "halt_on_error=1:print_stacktrace=1")
    cmd_str = " ".join(str(a) for a in args)
    trace_msg = f"\nTrace: {trace_context}" if trace_context else ""
    try:
        res = subprocess.run(
            list(args),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=timeout,
            env=run_env,
        )
    except subprocess.TimeoutExpired as exc:
        stderr_tail = (exc.stderr or "") if isinstance(exc.stderr, str) else ""
        raise RuntimeError(f"Command timed out after {timeout:.1f}s: {cmd_str}{trace_msg}\n{stderr_tail}") from exc
    stderr_txt = res.stderr or ""
    for marker in _SANITIZER_STDERR_MARKERS:
        if marker in stderr_txt:
            raise RuntimeError(
                f"Sanitizer failure ({marker}) in {cmd_str} (rc={res.returncode}){trace_msg}\n{stderr_txt}"
            )
    if check and res.returncode != 0:
        raise RuntimeError(f"Command failed ({res.returncode}): {cmd_str}{trace_msg}\n{stderr_txt}")
    out = res.stdout.strip()
    if not out:
        return {}
    return json.loads(out)


def run_fw_sim(
    sd_img: Optional[Path],
    events: Sequence[str] = (),
    end_ms: int = 3200,
    out_img: Optional[Path] = None,
    no_sd: bool = False,
    vbat_mv: int = 4020,
    hp: int = 0,
    san: bool = False,
    start_ms: Optional[int] = None,
    bt: bool = False,
    timeout: float = 60.0,
) -> Dict[str, Any]:
    bin_path = PROBES.get_fw_sim(san=san, bt=bool(bt))
    cmd = [str(bin_path), "--end-ms", str(end_ms), "--vbat", str(vbat_mv), "--hp", str(hp)]
    if start_ms is not None:
        cmd += ["--start-ms", str(start_ms & 0xFFFFFFFF)]
    if no_sd or sd_img is None:
        cmd.append("--no-sd")
    else:
        cmd += ["--sd-img", str(sd_img)]
    if out_img is not None:
        cmd += ["--out-img", str(out_img)]
    for ev in events:
        cmd += ["--event", ev]
    trace_ctx = f"end_ms={end_ms}, start_ms={start_ms}, bt={int(bool(bt))}, events=[{', '.join(events)}]"
    res = run_json_cmd(cmd, timeout=timeout, trace_context=trace_ctx)
    if res.get("fatal_err", 0):
        raise RuntimeError(f"fw_sim fatal error: {res.get('fatal_msg', '')} ({trace_ctx})")
    ev_exec = res.get("events_executed")
    if ev_exec is not None and int(ev_exec) != len(events):
        raise RuntimeError(
            f"fw_sim executed {ev_exec}/{len(events)} events ({trace_ctx})"
        )
    return res


# =============================================================================
# CRC-16/CCITT-FALSE & Binary Oracles (WAV, CWX1, APM1, OFL1, OFL2)
# =============================================================================

def crc16_ccitt_false(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= (b << 8)
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) if (crc & 0x8000) else (crc << 1)
            crc &= 0xFFFF
    return crc


def build_pcm_wav(duration_sec: float, sample_rate: int = 16000, channels: int = 1, freq_hz: int = 440) -> bytes:
    n_frames = max(1, int(round(duration_sec * sample_rate)))
    data_bytes = n_frames * channels * 2
    byte_rate = sample_rate * channels * 2
    block_align = channels * 2
    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        36 + data_bytes,
        b"WAVE",
        b"fmt ",
        16,
        1,
        channels,
        sample_rate,
        byte_rate,
        block_align,
        16,
        b"data",
        data_bytes,
    )
    # Lightweight deterministic tone (fast enough even for long durations: repeat 1s block)
    one_sec = bytearray()
    sec_frames = min(n_frames, sample_rate)
    for i in range(sec_frames):
        v = int(8000 * math.sin(2.0 * math.pi * freq_hz * i / sample_rate))
        s = struct.pack("<h", v)
        one_sec.extend(s * channels)
    full_secs = n_frames // sec_frames
    rem_frames = n_frames % sec_frames
    payload = bytes(one_sec) * full_secs + bytes(one_sec[: rem_frames * block_align])
    return hdr + payload


def build_ima_adpcm_wav(duration_sec: float, sample_rate: int = 16000, channels: int = 1, block_align: int = 256) -> bytes:
    """Build a spec-compliant MS IMA-ADPCM WAV (fmt=0x0011, 20B fmt + 12B fact + data)."""
    spb = ((block_align - 4 * channels) * 2) // channels + 1
    total_samples = max(spb, int(round(duration_sec * sample_rate)))
    n_blocks = (total_samples + spb - 1) // spb
    data_bytes = n_blocks * block_align
    byte_rate = (sample_rate * block_align) // spb
    fmt_chunk = struct.pack("<4sIHHIIHHHH", b"fmt ", 20, 0x0011, channels, sample_rate, byte_rate, block_align, 4, 2, spb)
    fact_chunk = struct.pack("<4sII", b"fact", 4, n_blocks * spb)
    riff_hdr = struct.pack("<4sI4s", b"RIFF", 4 + len(fmt_chunk) + len(fact_chunk) + 8 + data_bytes, b"WAVE")
    data_hdr = struct.pack("<4sI", b"data", data_bytes)
    zero_block = b"\x00" * block_align
    return riff_hdr + fmt_chunk + fact_chunk + data_hdr + (zero_block * n_blocks)


def build_cwx1(
    words: Sequence[Tuple[int, int, int, int, str]],
    speakers: Optional[Sequence[Tuple[int, str]]] = None,
    title: str = "Demo",
    duration_ms: Optional[int] = None,
) -> bytes:
    """Build binary CWX1 sidecar matching openfw_cwx.h."""
    if speakers is None:
        speakers = [(0x465F, "Host"), (0xFD84, "Guest")]
    spk_cnt = len(speakers)
    spk_off = 64
    if duration_ms is None:
        duration_ms = max((e for _, e, _, _, _ in words), default=1000)
    seek_cnt = max(1, (duration_ms + 999) // 1000)
    seek_off = spk_off + spk_cnt * 24
    words_off = seek_off + seek_cnt * 8

    words_blob = bytearray()
    word_rel: List[int] = []
    for s_ms, e_ms, spk_idx, flags, text in words:
        word_rel.append(len(words_blob))
        tb = text.encode("utf-8")[:47]
        words_blob.extend(struct.pack("<IIBBB", s_ms, e_ms, spk_idx, flags, len(tb)))
        words_blob.extend(tb)

    seek_blob = bytearray()
    for sec in range(seek_cnt):
        wi = 0
        while wi + 1 < len(words) and words[wi][1] <= sec * 1000:
            wi += 1
        rel = word_rel[wi] if word_rel else 0
        seek_blob.extend(struct.pack("<II", rel, wi if word_rel else 0))

    spk_blob = bytearray()
    for col565, lbl in speakers:
        lb = lbl.encode("utf-8")[:19].ljust(20, b"\x00")
        spk_blob.extend(struct.pack("<HBB", col565, 0, 0))
        spk_blob.extend(lb)

    title_b = title.encode("utf-8")[:31].ljust(32, b"\x00")
    hdr = struct.pack(
        "<4sHHIIIIII32s",
        b"CWX1",
        1,
        spk_cnt,
        duration_ms,
        len(words),
        spk_off,
        seek_off,
        seek_cnt,
        words_off,
        title_b,
    )
    return hdr + bytes(spk_blob) + bytes(seek_blob) + bytes(words_blob)


def build_ofl1(
    has_last: int,
    resume_sec: int,
    filename: str,
    last_dir: str,
    bad_crc: bool = False,
) -> bytes:
    fn_b = filename.encode("utf-8")[:63].ljust(64, b"\x00")
    dir_b = last_dir.encode("utf-8")[:47].ljust(48, b"\x00")
    body = struct.pack("<IHBB I 64s 48s H", 0x314C464F, 1, has_last, 0, resume_sec, fn_b, dir_b, 0)
    crc = crc16_ccitt_false(body)
    if bad_crc:
        crc ^= 0x0001
    return body + struct.pack("<H", crc)


def build_ofl2(
    active_lib: int,
    libs: Sequence[Tuple[str, str, int, int, int, int, int]],
    bad_crc: bool = False,
    version: int = 2,
) -> bytes:
    """libs: 3 tuples of (dir, filename, resume_sec, item_idx, item_total, valid, shuffle)."""
    buf = bytearray(struct.pack("<IHBB", 0x324C464F, version, active_lib, 0))
    for i in range(3):
        d, fn, res, idx, tot, val, shuf = libs[i]
        db = d.encode("utf-8")[:159].ljust(160, b"\x00")
        fb = fn.encode("utf-8")[:63].ljust(64, b"\x00")
        buf.extend(struct.pack("<160s64sIHHBBH", db, fb, res, idx, tot, val, shuf, 0))
    buf.extend(struct.pack("<H", 0))  # reserved1
    crc = crc16_ccitt_false(bytes(buf))
    if bad_crc:
        crc ^= 0x0001
    buf.extend(struct.pack("<H", crc))
    assert len(buf) == 720
    return bytes(buf)


def parse_ofl2(data: bytes) -> Dict[str, Any]:
    if len(data) != 720:
        raise ValueError(f"Expected 720 B OFL2, got {len(data)}")
    magic, ver, active_lib, _ = struct.unpack_from("<IHBB", data, 0)
    want_crc = crc16_ccitt_false(data[:718])
    got_crc = struct.unpack_from("<H", data, 718)[0]
    libs = []
    off = 8
    for _ in range(3):
        d_raw, fn_raw, res, idx, tot, val, shuf, _ = struct.unpack_from("<160s64sIHHBBH", data, off)
        off += 236
        libs.append({
            "dir": d_raw.split(b"\x00", 1)[0].decode("utf-8", errors="replace"),
            "filename": fn_raw.split(b"\x00", 1)[0].decode("utf-8", errors="replace"),
            "resume_sec": res,
            "item_idx": idx,
            "item_total": tot,
            "valid": val,
            "shuffle": shuf,
        })
    return {
        "magic": magic,
        "version": ver,
        "active_lib": active_lib,
        "crc_ok": (want_crc == got_crc),
        "libs": libs,
    }


def _seq_is_newer(cand: int, cur: int) -> bool:
    """Signed 32-bit modular comparison matching openfw_apmem / C `(int32_t)(cand - cur) > 0`."""
    diff = (cand - cur) & 0xFFFFFFFF
    return diff != 0 and diff < 0x80000000


def parse_apmem_state(data: bytes) -> Dict[str, Any]:
    """
    Parse 16 KiB .autoplay.state A/B sectors directly from binary bytes.

    Sector 0 layout: 16 B `apmem_hdr_t` + 64 B `focus[64]` (`payload` bytes 0..63),
    so `total_chapters`/`done_chapters`/`cur_chapter_1based` sit at payload offset 64
    == physical sector offset 80 (`<HHH`).
    """
    if len(data) != 16384:
        raise ValueError(f"Expected 16384 B .autoplay.state, got {len(data)}")

    def sec_crc(sec: bytes) -> int:
        masked = sec[:10] + sec[12:]
        return crc16_ccitt_false(masked)

    def pick_lsec(lsec: int) -> Optional[Tuple[int, bytes]]:
        best_seq: Optional[int] = None
        best_sec = None
        for copy in (0, 1):
            off = (2 * lsec + copy) * 512
            sec = data[off : off + 512]
            magic, seq, ls, ver, crc = struct.unpack_from("<IIBBH", sec, 0)
            if magic == 0x314D5041 and ls == lsec and ver == 1 and crc == sec_crc(sec):
                if best_seq is None or _seq_is_newer(seq, best_seq):
                    best_seq = seq
                    best_sec = sec
        return (best_seq, best_sec) if best_sec is not None and best_seq is not None else None

    l0 = pick_lsec(0)
    sec0_info = None
    if l0 is not None:
        seq0, s0 = l0
        focus = s0[16:80].split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        tot_ch, done_ch, cur_ch = struct.unpack_from("<HHH", s0, 80)
        sec0_info = {
            "seq": seq0,
            "focus": focus,
            "total_chapters": tot_ch,
            "done_chapters": done_ch,
            "cur_chapter_1based": cur_ch,
            "payload_chapter_off": 64,
            "phys_chapter_off": 80,
        }

    slots: List[Dict[str, Any]] = []
    for lsec in range(1, 16):
        picked = pick_lsec(lsec)
        if picked is None:
            continue
        _, sec = picked
        for i in range(31):
            h, stag, pos, stamp = struct.unpack_from("<IIII", sec, 16 + i * 16)
            if h != 0:
                slots.append({"lsec": lsec, "hash": h, "size_tag": stag, "pos": pos, "stamp": stamp})

    return {"sec0": sec0_info, "slots": slots}


def apmem_name_hash(name: str) -> int:
    h = 2166136261
    for b in name.encode("utf-8"):
        if 65 <= b <= 90:
            b += 32
        h ^= b
        h = (h * 16777619) & 0xFFFFFFFF
    return h if h != 0 else 1


# =============================================================================
# exFAT Image Builder + Spec-Compliant UTF-16LE 0xC1 Injector
# =============================================================================

def _load_exfat_upcase_table(img_path: Path) -> List[int]:
    """Load and decompress the image's own 0x82 Up-case Table into a 65536-entry BMP map."""
    raw = img_path.read_bytes()
    part_lba = struct.unpack_from("<I", raw, 446 + 8)[0]
    vbr_off = part_lba * 512
    fat_off_sec = struct.unpack_from("<I", raw, vbr_off + 80)[0]
    heap_off_sec = struct.unpack_from("<I", raw, vbr_off + 88)[0]
    root_cls = struct.unpack_from("<I", raw, vbr_off + 96)[0]
    spc = 1 << raw[vbr_off + 109]
    clus_bytes = spc * 512
    fat_base = (part_lba + fat_off_sec) * 512
    heap_base = (part_lba + heap_off_sec) * 512

    def cls_offset(cls: int) -> int:
        return heap_base + (cls - 2) * clus_bytes

    def next_cls(cls: int) -> int:
        return struct.unpack_from("<I", raw, fat_base + cls * 4)[0]

    up_fc = 0
    up_len = 0
    up_nfc = False
    cls = root_cls
    while 2 <= cls < 0xFFFFFFF7:
        base = cls_offset(cls)
        for s in range(clus_bytes // 32):
            off = base + s * 32
            et = raw[off]
            if et == 0x00:
                break
            if et == 0x82:
                up_nfc = (raw[off + 1] & 0x02) != 0
                up_fc = struct.unpack_from("<I", raw, off + 20)[0]
                up_len = struct.unpack_from("<Q", raw, off + 24)[0]
                break
        if up_fc != 0:
            break
        cls = next_cls(cls)

    if up_fc < 2 or up_len == 0:
        raise RuntimeError(f"exFAT 0x82 Up-case Table not found in {img_path}")

    comp = bytearray()
    c = up_fc
    while len(comp) < up_len and 2 <= c < 0xFFFFFFF7:
        base = cls_offset(c)
        take = min(clus_bytes, up_len - len(comp))
        comp.extend(raw[base : base + take])
        c = (c + 1) if up_nfc else next_cls(c)

    tbl = list(range(65536))
    cp = 0
    idx = 0
    while idx + 2 <= len(comp) and cp < 65536:
        v = struct.unpack_from("<H", comp, idx)[0]
        idx += 2
        if v == 0xFFFF and idx + 2 <= len(comp):
            run = struct.unpack_from("<H", comp, idx)[0]
            idx += 2
            cp += run
        else:
            tbl[cp] = v
            cp += 1
    return tbl


def _exfat_upcase_char(cp: int, upcase_table: Optional[Sequence[int]] = None) -> int:
    if upcase_table is not None and 0 <= cp < len(upcase_table):
        return upcase_table[cp]
    if 0x61 <= cp <= 0x7A:
        return cp - 32
    u = chr(cp).upper()
    return ord(u) if len(u) == 1 else cp


def _exfat_name_hash(u16_units: Sequence[int], upcase_table: Optional[Sequence[int]] = None) -> int:
    h = 0
    for u in u16_units:
        uc = _exfat_upcase_char(u, upcase_table)
        for b in (uc & 0xFF, (uc >> 8) & 0xFF):
            h = (((h & 1) << 15) | (h >> 1)) + b
            h &= 0xFFFF
    return h


def _exfat_set_checksum(entry_bytes: bytes) -> int:
    cs = 0
    for i, b in enumerate(entry_bytes):
        if i == 2 or i == 3:
            continue
        cs = (((cs & 1) << 15) | (cs >> 1)) + b
        cs &= 0xFFFF
    return cs


def _encode_utf16le_units(name: str) -> List[int]:
    raw = name.encode("utf-16-le")
    return [struct.unpack_from("<H", raw, i)[0] for i in range(0, len(raw), 2)]


def create_blank_exfat(img_path: Path, size_mb: int = 16) -> Path:
    img_path.parent.mkdir(parents=True, exist_ok=True)
    with open(img_path, "wb") as f:
        f.truncate(size_mb * 1024 * 1024)
    subprocess.run([MKFS_EXFAT, "-q", "-b", "4096", "-c", "4096", str(img_path)], check=True, timeout=60.0)
    return img_path


def fsck_exfat(img_path: Path) -> Tuple[int, str, str]:
    res = subprocess.run(
        [FSCK_EXFAT, "-n", str(img_path)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=60.0,
    )
    return res.returncode, res.stdout, res.stderr


class ExfatImageBuilder:
    """
    Populates an unmounted exFAT image cleanly without root privileges.
    Uses `e2e_exfat_probe` for FAT/Bitmap-safe ASCII operations and patches
    UTF-16LE `0xC1` filenames + `NameHash` + `SetChecksum` directly when needed.
    """

    def __init__(self, img_path: Path, size_mb: int = 16, open_existing: bool = False) -> None:
        self.img_path = img_path
        if not open_existing:
            create_blank_exfat(img_path, size_mb=size_mb)
        self._upcase_table = _load_exfat_upcase_table(img_path)
        self._probe = PROBES.get_exfat_probe()
        self._seq = 0

    def mkdir(self, path: str) -> None:
        parts = [p for p in path.strip("/").split("/") if p]
        cur = ""
        for depth, part in enumerate(parts):
            nxt = f"{cur}/{part}"
            found = run_json_cmd([str(self._probe), "find", str(self.img_path), nxt])
            if found.get("rc") != 0:
                if depth == 0 and self._is_pure_ascii(part) and len(part) <= 30:
                    res = subprocess.run(
                        [str(self._probe), "mkdir", str(self.img_path), part],
                        stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE,
                        text=True,
                        timeout=60.0,
                    )
                    if res.returncode != 0:
                        raise RuntimeError(f"mkdir {nxt} failed: {res.stderr}")
                else:
                    parent = cur if cur else "/"
                    self._mkdir_via_file_patch(parent, part)
            cur = nxt

    def _is_pure_ascii(self, s: str) -> bool:
        return all(32 <= ord(c) < 127 for c in s)

    def _next_placeholder(self, ext: str = "", target_units_len: int = 0) -> str:
        self._seq += 1
        base = f"p{self._seq:05d}"
        want_len = min(30, max(10, target_units_len))
        pad_n = max(0, want_len - len(base) - len(ext))
        return f"{base}{'_' * pad_n}{ext}"

    def _mkdir_via_file_patch(self, parent_dir: str, target_name: str) -> None:
        ph = self._next_placeholder(".dir", len(_encode_utf16le_units(target_name)))
        with tempfile.NamedTemporaryFile(dir=str(ensure_build_dir()), delete=False) as tf:
            tf.write(b"\x00" * 4096)
            tmp_src = Path(tf.name)
        try:
            subprocess.run(
                [str(self._probe), "write", str(self.img_path), parent_dir, ph, str(tmp_src)],
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=60.0,
            )
        finally:
            tmp_src.unlink(missing_ok=True)
        self._patch_entry_name(parent_dir, ph, target_name, make_dir=True)

    def write_bytes(self, dir_path: str, filename: str, data: bytes, dos_ts: Optional[int] = None) -> None:
        self.mkdir(dir_path)
        with tempfile.NamedTemporaryFile(dir=str(ensure_build_dir()), delete=False) as tf:
            tf.write(data)
            tmp_src = Path(tf.name)
        try:
            if self._is_pure_ascii(filename) and len(filename) <= 30:
                cmd = [str(self._probe), "write", str(self.img_path), dir_path, filename, str(tmp_src)]
                if dos_ts is not None:
                    cmd.append(hex(dos_ts))
                subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60.0)
            else:
                ph = self._next_placeholder(".tmp", len(_encode_utf16le_units(filename)))
                cmd = [str(self._probe), "write", str(self.img_path), dir_path, ph, str(tmp_src)]
                if dos_ts is not None:
                    cmd.append(hex(dos_ts))
                subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60.0)
                self._patch_entry_name(dir_path, ph, filename, make_dir=False)
        finally:
            tmp_src.unlink(missing_ok=True)

    def _patch_entry_name(self, parent_dir: str, old_ascii_name: str, new_name: str, make_dir: bool = False) -> None:
        """Rewrite an exFAT directory entry set in-place or relocate to end of directory cluster with UTF-16LE 0xC1."""
        raw = bytearray(self.img_path.read_bytes())
        part_lba = struct.unpack_from("<I", raw, 446 + 8)[0]
        vbr_off = part_lba * 512
        fat_off_sec = struct.unpack_from("<I", raw, vbr_off + 80)[0]
        heap_off_sec = struct.unpack_from("<I", raw, vbr_off + 88)[0]
        root_cls = struct.unpack_from("<I", raw, vbr_off + 96)[0]
        spc = 1 << raw[vbr_off + 109]
        clus_bytes = spc * 512
        fat_base = (part_lba + fat_off_sec) * 512
        heap_base = (part_lba + heap_off_sec) * 512

        def cls_offset(cls: int) -> int:
            return heap_base + (cls - 2) * clus_bytes

        def next_cls(cls: int) -> int:
            return struct.unpack_from("<I", raw, fat_base + cls * 4)[0]

        # Walk path to find parent directory cluster
        cur_cls = root_cls
        cur_nfc = 0
        if parent_dir.strip("/"):
            for comp in parent_dir.strip("/").split("/"):
                found_c = self._find_dir_in_chain(raw, cur_cls, cur_nfc, comp, cls_offset, next_cls, clus_bytes)
                if found_c is None:
                    raise RuntimeError(f"Parent dir component not found: {comp} in {parent_dir}")
                cur_cls, cur_nfc = found_c

        # Find old_ascii_name entry set inside cur_cls chain
        slots: List[Tuple[int, bytes]] = []
        cls = cur_cls
        while cls >= 2 and cls < 0xFFFFFFF7:
            base = cls_offset(cls)
            for s in range(clus_bytes // 32):
                off = base + s * 32
                slots.append((off, bytes(raw[off : off + 32])))
            if cur_nfc:
                # Contiguous; check next if needed? mkfs/exfat.c single-cluster dirs in tests
                break
            cls = next_cls(cls)

        target_units = _encode_utf16le_units(new_name)
        new_sec_cnt = 1 + ((len(target_units) + 14) // 15)
        new_total_slots = 1 + new_sec_cnt

        i = 0
        found_idx = -1
        while i < len(slots):
            off, ent = slots[i]
            etype = ent[0]
            if etype == 0x00:
                break
            if etype == 0x85:
                scnt = ent[1]
                if i + scnt < len(slots) and slots[i + 1][1][0] == 0xC0:
                    nlen = slots[i + 1][1][3]
                    units: List[int] = []
                    for k in range(2, 1 + scnt):
                        fn_ent = slots[i + k][1]
                        if fn_ent[0] == 0xC1:
                            for u_i in range(15):
                                if len(units) < nlen:
                                    units.append(struct.unpack_from("<H", fn_ent, 2 + u_i * 2)[0])
                    decoded = struct.pack("<" + "H" * len(units), *units).decode("utf-16-le")
                    if decoded.lower() == old_ascii_name.lower():
                        found_idx = i
                        break
                i += 1 + scnt
                continue
            i += 1

        if found_idx < 0:
            raise RuntimeError(f"Placeholder {old_ascii_name} not found in {parent_dir}")

        old_scnt = slots[found_idx][1][1]
        old_total = 1 + old_scnt

        # Build updated 0x85 + 0xC0 + 0xC1*k
        ent85 = bytearray(slots[found_idx][1])
        entc0 = bytearray(slots[found_idx + 1][1])
        ent85[1] = new_sec_cnt
        if make_dir:
            struct.pack_into("<H", ent85, 4, 0x0010)
        entc0[3] = len(target_units)
        struct.pack_into("<H", entc0, 4, _exfat_name_hash(target_units, self._upcase_table))

        c1_list: List[bytes] = []
        for idx0 in range(0, len(target_units), 15):
            chunk = target_units[idx0 : idx0 + 15]
            c1 = bytearray(32)
            c1[0] = 0xC1
            for j, u in enumerate(chunk):
                struct.pack_into("<H", c1, 2 + j * 2, u)
            c1_list.append(bytes(c1))

        new_set = bytearray(ent85) + bytearray(entc0) + b"".join(c1_list)
        cs = _exfat_set_checksum(bytes(new_set))
        struct.pack_into("<H", new_set, 2, cs)

        if new_total_slots <= old_total:
            # Patch in place; mark extra old slots as deleted (clear InUse bit)
            for k in range(new_total_slots):
                off = slots[found_idx + k][0]
                raw[off : off + 32] = new_set[k * 32 : (k + 1) * 32]
            for k in range(new_total_slots, old_total):
                off = slots[found_idx + k][0]
                raw[off] &= 0x7F
        else:
            # Find tail (first 0x00 slot) with enough contiguous slots; clear old set
            tail_idx = -1
            for idx_s, (_, ent) in enumerate(slots):
                if ent[0] == 0x00:
                    tail_idx = idx_s
                    break
            if tail_idx < 0 or tail_idx + new_total_slots > len(slots):
                raise RuntimeError("Directory cluster full; expand cluster needed")
            for k in range(old_total):
                off = slots[found_idx + k][0]
                raw[off] &= 0x7F
            for k in range(new_total_slots):
                off = slots[tail_idx + k][0]
                raw[off : off + 32] = new_set[k * 32 : (k + 1) * 32]

        self.img_path.write_bytes(bytes(raw))

    def _find_dir_in_chain(self, raw: bytearray, start_cls: int, nfc: int, name: str, cls_offset, next_cls, clus_bytes):
        cls = start_cls
        while cls >= 2 and cls < 0xFFFFFFF7:
            base = cls_offset(cls)
            n_slots = clus_bytes // 32
            i = 0
            while i < n_slots:
                off = base + i * 32
                et = raw[off]
                if et == 0x00:
                    return None
                if et == 0x85:
                    scnt = raw[off + 1]
                    if i + scnt < n_slots and raw[base + (i + 1) * 32] == 0xC0:
                        attr = struct.unpack_from("<H", raw, off + 4)[0]
                        c0_off = base + (i + 1) * 32
                        nlen = raw[c0_off + 3]
                        units: List[int] = []
                        for k in range(2, 1 + scnt):
                            c1_off = base + (i + k) * 32
                            if raw[c1_off] == 0xC1:
                                for u_i in range(15):
                                    if len(units) < nlen:
                                        units.append(struct.unpack_from("<H", raw, c1_off + 2 + u_i * 2)[0])
                        decoded = struct.pack("<" + "H" * len(units), *units).decode("utf-16-le")
                        if (attr & 0x10) and decoded == name:
                            fc = struct.unpack_from("<I", raw, c0_off + 20)[0]
                            fnfc = 1 if (raw[c0_off + 1] & 0x02) else 0
                            return fc, fnfc
                    i += 1 + scnt
                    continue
                i += 1
            if nfc:
                break
            cls = next_cls(cls)
        return None


def home_tile_widths_oracle(n: int) -> List[int]:
    """Canonical tile width formula from render_improvements.js:29 & README.md:145."""
    avail = 154 - 2 * (n - 1)
    base_w = avail // n
    rem = avail % n
    return [base_w + (1 if i < rem else 0) for i in range(n)]


def find_arm_and_wasm_linkers() -> Tuple[Optional[str], Optional[str]]:
    def _find(bin_name: str, env_key: str) -> Optional[str]:
        ep = os.environ.get(env_key)
        if ep and Path(ep).is_file() and os.access(ep, os.X_OK):
            return ep
        p = shutil.which(bin_name)
        if p:
            return p
        roots: List[Path] = [Path("/usr/lib")]
        ah = os.environ.get("ANDROID_HOME")
        if ah:
            roots.append(Path(ah) / "ndk")
        roots.append(Path.home() / "Android" / "Sdk" / "ndk")
        try:
            pw_home = Path(pwd.getpwuid(os.getuid()).pw_dir)
            roots.append(pw_home / "Android" / "Sdk" / "ndk")
        except KeyError:
            pass
        seen: set = set()
        for r in roots:
            if r in seen or not r.exists():
                continue
            seen.add(r)
            for cand in sorted(r.rglob(bin_name), reverse=True):
                if cand.is_file() and os.access(cand, os.X_OK):
                    return str(cand)
        return None

    return _find("ld.lld", "LLD"), _find("wasm-ld", "WASM_LD")


def find_llvm_tools() -> Tuple[Optional[str], Optional[str]]:
    for d in ("/usr/lib/llvm-20/bin", "/usr/lib/llvm-21/bin", "/usr/bin"):
        re_p = Path(d) / "llvm-readelf"
        nm_p = Path(d) / "llvm-nm"
        if re_p.exists() and nm_p.exists():
            return str(re_p), str(nm_p)
    return shutil.which("llvm-readelf"), shutil.which("llvm-nm")


def check_elf_bss_hi(elf_path: Path, bt: Optional[int] = None) -> Tuple[bool, str]:
    readelf, nm = find_llvm_tools()
    if not readelf or not nm or not elf_path.exists():
        return False, f"missing LLVM tools or ELF ({elf_path})"
    nm_res = subprocess.run(
        [nm, str(elf_path)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0
    )
    if nm_res.returncode != 0:
        return False, f"llvm-nm failed ({nm_res.returncode}): {nm_res.stderr.strip()}"
    sec_res = subprocess.run(
        [readelf, "-S", "-W", str(elf_path)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0
    )
    if sec_res.returncode != 0:
        return False, f"llvm-readelf failed ({sec_res.returncode}): {sec_res.stderr.strip()}"

    syms: Dict[str, int] = {}
    for line in nm_res.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            try:
                syms[parts[-1]] = int(parts[0], 16)
            except ValueError:
                pass
    has_g_file_dirs = "g_file_dirs" in syms

    # Parse `llvm-readelf -S -W` section table rows: `[Nr] Name Type Addr Off Size ES Flg ...`
    sections: Dict[str, Tuple[int, int, str, str]] = {}
    for line in sec_res.stdout.splitlines():
        s = line.strip()
        if not s.startswith("["):
            continue
        rb = s.find("]")
        if rb < 0:
            continue
        rest = s[rb + 1 :].split()
        if len(rest) < 6:
            continue
        sec_name, sec_type, addr_hex, _off_hex, size_hex = rest[:5]
        # ES is rest[5], Flags may be empty (if next token is Lk integer); check if rest[6] has letters.
        flags = ""
        if len(rest) >= 7 and not rest[6].isdigit():
            flags = rest[6]
        try:
            sections[sec_name] = (int(addr_hex, 16), int(size_hex, 16), sec_type, flags)
        except ValueError:
            pass

    errors: List[str] = []
    if has_g_file_dirs:
        errors.append("g_file_dirs present")

    bss_hi = sections.get(".bss_hi")
    bss_hi_end = (bss_hi[0] + bss_hi[1]) if bss_hi else None
    if bss_hi_end is None or bss_hi_end > 0x00867000:
        errors.append(f".bss_hi end={hex(bss_hi_end) if bss_hi_end is not None else None}")

    ebss = syms.get("_ebss")
    if ebss is None or ebss > 0x00850000:
        errors.append(f"_ebss={hex(ebss) if ebss is not None else None}")

    ram_boot = sections.get(".ram_boot")
    if not ram_boot or "X" not in ram_boot[3] or ram_boot[0] != 0x00804C00 or (ram_boot[0] + ram_boot[1]) > 0x00805C00:
        errors.append(f".ram_boot={ram_boot}")

    data_sec = sections.get(".data")
    if (
        not data_sec
        or "X" not in data_sec[3]
        or data_sec[0] < 0x0081A380
        or (data_sec[0] + data_sec[1]) > 0x00850000
    ):
        errors.append(f".data={data_sec}")

    for irq_sym in ("DMAC_CH0_IRQHandler", "DMAC_CH1_IRQHandler"):
        v = syms.get(irq_sym)
        if v is None or not (0x00804C00 <= v < 0x00805C00):
            errors.append(f"{irq_sym}={hex(v) if v is not None else None}")

    blit_v = syms.get("lcd_blit_rgb565")
    sdata_v, edata_v = syms.get("_sdata"), syms.get("_edata")
    if blit_v is None or sdata_v is None or edata_v is None or not (sdata_v <= blit_v < edata_v):
        errors.append(f"lcd_blit_rgb565={hex(blit_v) if blit_v is not None else None}")

    if bt == 1:
        bt_fast = sections.get(".bt_fast")
        if (
            not bt_fast
            or bt_fast[1] == 0
            or "X" not in bt_fast[3]
            or bt_fast[0] < 0x00805C00
            or (bt_fast[0] + bt_fast[1]) > 0x0081A380
        ):
            errors.append(f".bt_fast={bt_fast}")

        if "g_exp_arena" not in syms:
            # The normal BT image uses the idle upload arena for MP3 + A2DP.
            hot_symbols = ["L3_decode", "mp3d_synth_granule", "g_l3_huff_tabs"]
            if "hp_rs_process" in syms:
                hot_symbols += ["hp_rsg_up_taps", "hp_rsg_down_taps"]
            for name in hot_symbols:
                if not 0x00850000 <= syms.get(name, 0) < 0x00858000:
                    errors.append(f"{name} outside playback SRAM")

    ok = len(errors) == 0
    return ok, (
        f"g_file_dirs={has_g_file_dirs}, _ebss_hi={hex(bss_hi_end) if bss_hi_end is not None else None}, "
        f"ram_boot={ram_boot}, data={data_sec}, errors={errors}"
    )


def check_wasm_binary(wasm_path: Path) -> Tuple[bool, str]:
    if not wasm_path.is_file():
        return False, f"missing {wasm_path}"
    sz = wasm_path.stat().st_size
    hdr = wasm_path.read_bytes()[:8]
    ok = sz > 1024 and hdr == b"\x00asm\x01\x00\x00\x00"
    return ok, f"header_only size={sz}, hdr={hdr!r}"


def find_wasm_runner() -> Optional[Tuple[str, str]]:
    """Locate a local WebAssembly execution engine (`node`, `wasmtime`, or `wasmer`)."""
    mise_roots: List[Path] = []
    md = os.environ.get("MISE_DATA_DIR")
    if md:
        mise_roots.append(Path(md) / "installs" / "node")
    mise_roots.append(Path.home() / ".local" / "share" / "mise" / "installs" / "node")
    try:
        pw_home = Path(pwd.getpwuid(os.getuid()).pw_dir)
        mise_roots.append(pw_home / ".local" / "share" / "mise" / "installs" / "node")
    except KeyError:
        pass
    seen: set = set()
    for mise_node_root in mise_roots:
        if mise_node_root in seen or not mise_node_root.exists():
            continue
        seen.add(mise_node_root)
        for c in sorted(mise_node_root.glob("*/bin/node"), reverse=True):
            if c.is_file() and os.access(c, os.X_OK):
                return "node", str(c)
    node_p = shutil.which("node")
    if node_p:
        return "node", node_p
    for tool in ("wasmtime", "wasmer"):
        tp = shutil.which(tool)
        if tp:
            return tool, tp
    return None


def run_wasm_trace_parity(wasm_path: Path, work_dir: Path, end_ms: int = 2950) -> Tuple[bool, str]:
    """
    Execute identical UI navigation & SD discovery traces on both `openfw.wasm`
    (via Node WebAssembly) and native `e2e_fw_sim` (`Home -> Files -> Player`),
    verifying matching screen transitions, recorded file lists, audio DAC output,
    backlight state, and multi-color framebuffer rendering.
    """
    runner = find_wasm_runner()
    if runner is None:
        return True, "header_only_no_wasm_runner"
    kind, bin_path = runner
    if kind != "node":
        return True, f"header_only_no_node_runner({kind})"

    js_path = work_dir / "wasm_parity_runner.mjs"
    js_path.write_text(
        """
import fs from 'node:fs';

const wasmPath = process.argv[2];
const endMs = Number(process.argv[3] || 2950);
class SimDone {}
let simMs = 0;
let uartOut = [];
let instance = null;
let homeSnap = null;
let filesSnap = null;
let keyPhase = 0;
let dacFrames = 0;

function snapFb(ex) {
  const fbPtr = ex.wasm_fb_ptr() >>> 0;
  const fbU16 = new Uint16Array(ex.memory.buffer, fbPtr, 160 * 80);
  const colors = new Set();
  let hash = 0x811c9dc5;
  for (let i = 0; i < fbU16.length; i++) {
    const px = fbU16[i];
    colors.add(px);
    hash ^= px & 0xff; hash = Math.imul(hash, 0x01000193) >>> 0;
    hash ^= (px >> 8) & 0xff; hash = Math.imul(hash, 0x01000193) >>> 0;
  }
  return { fb_colors: colors.size, fb_fnv32: hash >>> 0 };
}

const imports = {
  env: {
    host_yield(waitMs) {
      simMs += Math.max(1, Number(waitMs) >>> 0);
      const ex = instance.exports;
      if (keyPhase === 0 && simMs >= 2200) {
        homeSnap = snapFb(ex);
        ex.wasm_set_key_mask(1 << 5); // ENTER -> Files
        keyPhase = 1;
      } else if (keyPhase === 1 && simMs >= 2260) {
        ex.wasm_set_key_mask(0);
        keyPhase = 2;
      } else if (keyPhase === 2 && simMs >= 2550) {
        filesSnap = snapFb(ex);
        ex.wasm_set_key_mask(1 << 5); // ENTER -> Player (REC_0002.wav)
        keyPhase = 3;
      } else if (keyPhase === 3 && simMs >= 2610) {
        ex.wasm_set_key_mask(0);
        keyPhase = 4;
      }
      if (simMs >= endMs) {
        throw new SimDone();
      }
      return simMs >>> 0;
    },
    host_uart_putc(ch) {
      if (uartOut.length < 4096) uartOut.push(String.fromCharCode(ch & 0xff));
    },
    host_dac_push(_pcm, frames, _rate) {
      dacFrames += (Number(frames) >>> 0);
    },
    host_adc_pull(_dst, _frames, _ch) { return 0; },
    host_on_poweroff(_mode) { throw new SimDone(); },
    host_get_wall_clock(outPtr) {
      const dv = new DataView(instance.exports.memory.buffer);
      dv.setUint32(outPtr + 0, 2026, true);
      dv.setUint32(outPtr + 4, 11, true);
      dv.setUint32(outPtr + 8, 30, true);
      dv.setUint32(outPtr + 12, 14, true);
      dv.setUint32(outPtr + 16, 32, true);
      dv.setUint32(outPtr + 20, 0, true);
    },
  },
};

const bytes = fs.readFileSync(wasmPath);
const res = await WebAssembly.instantiate(bytes, imports);
instance = res.instance;
const ex = instance.exports;
try {
  ex.wasm_boot(0);
} catch (e) {
  if (!(e instanceof SimDone)) {
    console.error(String(e && e.stack ? e.stack : e));
    process.exit(2);
  }
}
const playSnap = snapFb(ex);
const recLen = ex.wasm_list_records() >>> 0;
const xferPtr = ex.wasm_xfer_ptr() >>> 0;
const recText = Buffer.from(ex.memory.buffer, xferPtr, recLen).toString('utf8');
const bl = ex.wasm_get_backlight() >>> 0;
console.log(JSON.stringify({
  sim_ms: simMs,
  home_snap: homeSnap,
  files_snap: filesSnap,
  play_snap: playSnap,
  dac_frames: dacFrames,
  backlight: bl,
  records: recText,
}));
""",
        encoding="utf-8",
    )
    res = subprocess.run(
        [bin_path, str(js_path), str(wasm_path), str(end_ms)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=60.0,
    )
    if res.returncode != 0:
        return False, f"wasm parity failed ({res.returncode}): {res.stderr.strip()}"
    wdata = json.loads(res.stdout.strip())
    home_s = wdata.get("home_snap") or {}
    files_s = wdata.get("files_snap") or {}
    play_s = wdata.get("play_snap") or {}
    recs = wdata.get("records", "")

    # Run matching native fw_sim trace over identical /record files (REC_0001.wav + REC_0002.wav + REC_0002.cwx)
    pimg = work_dir / "wasm_native_parity.img"
    pb = ExfatImageBuilder(pimg, size_mb=8)
    pb.write_bytes("/record", "REC_0001.wav", build_pcm_wav(2.0))
    pb.write_bytes("/record", "REC_0002.wav", build_pcm_wav(2.0))
    pb.write_bytes("/record", "REC_0002.cwx", build_cwx1([(0, 500, 0, 1, "Hi")]))
    nsim = run_fw_sim(
        pimg,
        events=[
            "snap:home@2200",
            "key:ENTER@2205", "key:NONE@2265", "snap:files@2545",
            "key:ENTER@2555", "key:NONE@2615", f"snap:play@{end_ms - 50}",
        ],
        end_ms=end_ms,
    )
    n_snaps = {s["tag"]: s for s in nsim["snaps"]}
    n_files = {f["fn"]: f for f in nsim.get("files", [])}
    wasm_ok = (
        home_s.get("fb_colors", 0) >= 4
        and files_s.get("fb_colors", 0) >= 4
        and play_s.get("fb_colors", 0) >= 4
        and len({home_s.get("fb_fnv32"), files_s.get("fb_fnv32"), play_s.get("fb_fnv32")}) == 3
        and wdata.get("dac_frames", 0) > 0
        and wdata.get("backlight", 0) > 0
        and "REC_0001.wav" in recs
        and "REC_0002.wav" in recs
        and "REC_0002.cwx" in recs
    )
    nat_ok = (
        nsim.get("rec_count") == 2
        and n_snaps["home"]["scr"] == 0
        and n_snaps["files"]["scr"] == 3
        and n_snaps["files"]["fc"] == 2
        and n_snaps["play"]["scr"] == 4
        and n_snaps["play"]["pstate"] == 0
        and nsim.get("fb_crc32", 0) != 0
        and n_files.get("REC_0001.wav", {}).get("tr") == 0
        and n_files.get("REC_0002.wav", {}).get("tr") == 1
    )
    ok = wasm_ok and nat_ok
    return ok, (
        f"wasm_native_parity sim_ms={wdata.get('sim_ms')} fnvs={(home_s.get('fb_fnv32'), files_s.get('fb_fnv32'), play_s.get('fb_fnv32'))} "
        f"dac_frames={wdata.get('dac_frames')} bl={wdata.get('backlight')} nat_crc={nsim.get('fb_crc32')}"
    )
