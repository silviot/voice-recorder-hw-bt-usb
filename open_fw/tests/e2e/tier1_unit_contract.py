#!/usr/bin/env python3
"""
Tier 1 — Unit & Feature Contract Tests (95 cases: T1-F01-01 .. T1-F19-05).

Every test derives expected outputs strictly from:
  - ORIGINAL_REQUEST.md
  - REVIEW_AND_IMPROVEMENTS.md
  - PROJECT.md § Feature Inventory & Interface Contracts
  - spec_miner_e2e_1/handoff.md § 4.0 & § 4.1

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import ast
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
from typing import Callable, List, Tuple

import e2e_common as ec

# DOS timestamp helper: (year-1980)<<9 | month<<5 | day  << 16 | hour<<11 | min<<5 | sec//2
def dos_ts(year: int, month: int, day: int, hour: int = 12, minute: int = 0, sec: int = 0) -> int:
    return (((year - 1980) << 9) | (month << 5) | day) << 16 | ((hour << 11) | (minute << 5) | (sec // 2))


def _press_seq(key: str, start_ms: int, dur_ms: int = 60) -> List[str]:
    return [f"key:{key}@{start_ms}", f"key:NONE@{start_ms + dur_ms}"]


def _hold_seq(key: str, start_ms: int, dur_ms: int) -> List[str]:
    return [f"key:{key}@{start_ms}", f"key:NONE@{start_ms + dur_ms}"]


# =============================================================================
# Feature #1: exfat.c UTF-8 LFN Read & name_eq_ci
# =============================================================================

def t1_f01_01(w: Path) -> Tuple[bool, str]:
    img = w / "f01_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Čapek/R.U.R.", "01_Úvod.wav", ec.build_pcm_wav(1.0))
    rc_f, _, err_f = ec.fsck_exfat(img)
    assert rc_f == 0, f"fsck failed: {err_f}"
    p = ec.PROBES.get_exfat_probe()
    authors = ec.run_json_cmd([str(p), "list", str(img), "/audiobooks"])
    books = ec.run_json_cmd([str(p), "list", str(img), "/audiobooks/Čapek"])
    chaps = ec.run_json_cmd([str(p), "list", str(img), "/audiobooks/Čapek/R.U.R."])
    fnd = ec.run_json_cmd([str(p), "find", str(img), "/audiobooks/Čapek/R.U.R./01_Úvod.wav"])
    a_names = [e["name"] for e in authors]
    b_names = [e["name"] for e in books]
    c_names = [e["name"] for e in chaps]
    ok = (
        "Čapek" in a_names
        and "R.U.R." in b_names
        and "01_Úvod.wav" in c_names
        and fnd.get("rc") == 0
        and fnd.get("name") == "01_Úvod.wav"
    )
    return ok, f"authors={a_names}, books={b_names}, chaps={c_names}, find={fnd}"


def t1_f01_02(w: Path) -> Tuple[bool, str]:
    img = w / "f01_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/music/Chœur/Rehearsal", "01_Écho.wav", wav)
    b.write_bytes("/audiobooks/Όμηρος/Ιλιάς", "01.wav", wav)
    b.write_bytes("/music/Хор/Новый альбом", "01_Пьеса.wav", wav)
    p = ec.PROBES.get_exfat_probe()
    m1 = [e["name"] for e in ec.run_json_cmd([str(p), "list", str(img), "/music"])]
    a1 = [e["name"] for e in ec.run_json_cmd([str(p), "list", str(img), "/audiobooks"])]
    t1 = [e["name"] for e in ec.run_json_cmd([str(p), "list", str(img), "/music/Chœur/Rehearsal"])]
    t2 = [e["name"] for e in ec.run_json_cmd([str(p), "list", str(img), "/music/Хор/Новый альбом"])]
    ok = (
        "Chœur" in m1
        and "Хор" in m1
        and "Όμηρος" in a1
        and "01_Écho.wav" in t1
        and "01_Пьеса.wav" in t2
    )
    return ok, f"music={m1}, books={a1}, t1={t1}, t2={t2}"


def t1_f01_03(w: Path) -> Tuple[bool, str]:
    img = w / "f01_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Čapek/R.U.R.", "01.wav", ec.build_pcm_wav(1.0))
    p = ec.PROBES.get_exfat_probe()
    exact = ec.run_json_cmd([str(p), "find", str(img), "/audiobooks/Čapek/r.u.r."])
    wrong_ascii = ec.run_json_cmd([str(p), "find", str(img), "/audiobooks/Capek/R.U.R."])
    wrong_case_bmp = ec.run_json_cmd([str(p), "find", str(img), "/audiobooks/čapek/r.u.r."])
    ok = (
        exact.get("rc") == 0
        and exact.get("name") == "R.U.R."
        and wrong_ascii.get("rc") != 0
        and wrong_case_bmp.get("rc") != 0
    )
    return ok, f"exact={exact}, wrong_ascii={wrong_ascii}, wrong_case_bmp={wrong_case_bmp}"


def t1_f01_04(w: Path) -> Tuple[bool, str]:
    img = w / "f01_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(0.2)
    for i in range(1, 50):
        b.write_bytes("/music/Chœur/Rehearsal", f"track_{i:02d}.wav", wav)
    b.write_bytes("/music/Chœur/Rehearsal", "01_Écho.wav", wav)
    p = ec.PROBES.get_exfat_probe()
    res = ec.run_json_cmd([str(p), "find_resume", str(img), "/music/Chœur/Rehearsal", "01_Écho.wav", "1"])
    ok = res.get("rc") == 0 and res.get("name") == "01_Écho.wav" and res.get("yields", 0) > 0
    return ok, f"res={res}"


def t1_f01_05(w: Path) -> Tuple[bool, str]:
    img = w / "f01_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.mkdir("/record")
    src = w / "cwx_src.bin"
    src.write_bytes(ec.build_cwx1([(0, 400, 0, 1, "hi")]))
    p = ec.PROBES.get_exfat_probe()
    r_ok = ec.run_json_cmd([str(p), "create", str(img), "/record", "REC_0001.cwx", str(src)], check=False)
    r_bad = ec.run_json_cmd([str(p), "create", str(img), "/record", "Č.cwx", str(src)], check=False)
    rc_fsck, _, err_fsck = ec.fsck_exfat(img)
    ok = r_ok.get("rc") == 0 and r_bad.get("rc") != 0 and rc_fsck == 0
    return ok, f"ascii_rc={r_ok.get('rc')}, nonascii_rc={r_bad.get('rc')}, fsck={rc_fsck} {err_fsck}"


# =============================================================================
# Feature #2: /cassini Strict Internal Only
# =============================================================================

def t1_f02_01(w: Path) -> Tuple[bool, str]:
    img = w / "f02_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(2.0)
    b.write_bytes("/record", "REC_0001.wav", wav, dos_ts(2026, 11, 20, 10, 0))
    b.write_bytes("/cassini", "meeting.wav", wav, dos_ts(2026, 11, 25, 10, 0))
    b.write_bytes("/cassini/notes", "a.wav", wav, dos_ts(2026, 11, 26, 10, 0))
    ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "save_settings_and_loc", str(img)])
    # Boot -> Home focus=1 (Files) -> press ENTER at 2300ms to open Files
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300) + ["snap:files@2600"], end_ms=2700)
    snap = sim["snaps"][0]
    names = [f["fn"] for f in sim["files"]]
    ok = snap["fc"] == 1 and names == ["REC_0001.wav"] and sim["rec_count"] == 1
    return ok, f"rec_count={sim['rec_count']}, fc={snap['fc']}, names={names}"


def t1_f02_02(w: Path) -> Tuple[bool, str]:
    img = w / "f02_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.mkdir("/record")
    b.mkdir("/record-ns")
    b.write_bytes("/cassini", "only_here.wav", ec.build_pcm_wav(2.0))
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300) + ["snap:files@2600"], end_ms=2700)
    snap = sim["snaps"][0]
    ok = sim["rec_count"] == 0 and snap["fc"] == 0 and snap["scr"] == 3  # UI_SCR_FILES
    return ok, f"rec_count={sim['rec_count']}, fc={snap['fc']}, scr={snap['scr']}"


def t1_f02_03(w: Path) -> Tuple[bool, str]:
    img = w / "f02_03.img"
    ec.ExfatImageBuilder(img, size_mb=8)
    p = ec.PROBES.get_persist_probe()
    res = ec.run_json_cmd([str(p), "save_settings_and_loc", str(img)])
    ok = (
        res.get("r1") == 0
        and res.get("r2") == 0
        and res.get("r3") == 0
        and res.get("r4") == 0
        and res.get("set_sz") == 64
        and res.get("loc_sz") == 720
        and res.get("lr") == 15
        and res.get("hl") == 1
    )
    return ok, f"res={res}"


def t1_f02_04(w: Path) -> Tuple[bool, str]:
    img = w / "f02_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.mkdir("/record")
    b.mkdir("/cassini")
    xr = ec.run_json_cmd([str(ec.PROBES.get_xrec_probe()), "put_cas_and_del", str(img)])
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300) + ["snap:files@2600"], end_ms=2700)
    ok = (
        "OK" in xr.get("putend_cas", "")
        and "+XREC:END" in xr.get("ls", "")
        and "meeting.wav" not in xr.get("ls", "")
        and sim["rec_count"] == 0
        and sim["snaps"][0]["fc"] == 0
    )
    return ok, f"xrec={xr}, rec_count={sim['rec_count']}"


def t1_f02_05(w: Path) -> Tuple[bool, str]:
    img = w / "f02_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/cassini", "README.html", b"<html><body>internal</body></html>")
    b.write_bytes("/cassini/sub", "track.wav", ec.build_pcm_wav(1.0))
    sim = ec.run_fw_sim(img, end_ms=2500)
    ok = sim["rec_count"] == 0 and sim["books_count"] == 0 and sim["music_count"] == 0
    return ok, f"counts=({sim['rec_count']},{sim['books_count']},{sim['music_count']})"


# =============================================================================
# Feature #3: apmem.c APMEM_POS_DONE & Tail Rule
# =============================================================================

def t1_f03_01(w: Path) -> Tuple[bool, str]:
    img = w / "f03_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/A/B", "ch01.wav", ec.build_pcm_wav(100.0))
    p = ec.PROBES.get_apmem_probe()
    pol = ec.run_json_cmd([str(p), "policy"])
    sl = ec.run_json_cmd([str(p), "save_load_pos", str(img), "/audiobooks/A/B", "ch01.wav", "1234", str(ec.APMEM_POS_DONE)])
    ok = (
        pol.get("APMEM_POS_DONE") == ec.APMEM_POS_DONE
        and pol.get("s_end") == ec.APMEM_POS_DONE
        and sl.get("rc_save") == 0
        and sl.get("rc_load") == 0
        and sl.get("pos") == ec.APMEM_POS_DONE
    )
    return ok, f"pol={pol}, sl={sl}"


def t1_f03_02(w: Path) -> Tuple[bool, str]:
    pol = ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "policy"])
    ok = (
        pol.get("s_591") == ec.APMEM_POS_DONE
        and pol.get("s_590") == ec.APMEM_POS_DONE
        and pol.get("s_589") == 589
    )
    return ok, f"pol={pol}"


def t1_f03_03(w: Path) -> Tuple[bool, str]:
    pol = ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "policy"])
    ok = pol.get("r_done") == 0 and pol.get("r_240") == 240
    return ok, f"pol={pol}"


def t1_f03_04(w: Path) -> Tuple[bool, str]:
    img = w / "f03_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(10.0)
    b.write_bytes("/audiobooks/Author/Book", "ch01.wav", wav)
    p = ec.PROBES.get_apmem_probe()
    ec.run_json_cmd([str(p), "save_load_pos", str(img), "/audiobooks/Author/Book", "ch01.wav", str(len(wav)), str(ec.APMEM_POS_DONE)])
    # Also verify UI M3 probe dimmed mark rendering & fw_sim replay from 0:00
    ui_m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    # Drive fw_sim: Home -> RIGHT to Books -> ENTER -> ENTER (book) -> ENTER (ch01)
    evs = (
        _press_seq("RIGHT", 2300)
        + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600)
        + _press_seq("ENTER", 2700)
        + _press_seq("ENTER", 2900)
        + ["snap:play@3150"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3300)
    snap = sim["snaps"][0]
    ok = ui_m3.get("grp_r1_col") == ec.UI_COL_DIM and snap["scr"] == 4 and snap["pos"] == 0
    return ok, f"ui_m3_col={ui_m3.get('grp_r1_col')}, scr={snap['scr']}, snap_pos={snap['pos']}"


def t1_f03_05(w: Path) -> Tuple[bool, str]:
    img = w / "f03_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/A/B", "ch01.wav", ec.build_pcm_wav(2.0))
    res = ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "torn_write", str(img), "/audiobooks/A/B", "ch01.wav", "1000"])
    ok = res.get("rc1") == 0 and res.get("rc2") == 0 and res.get("rc_cor") == 0 and res.get("rc_after") == 0 and res.get("fallback_pos") == ec.APMEM_POS_DONE
    return ok, f"res={res}"


# =============================================================================
# Feature #4: apmem.c Sector-0 Book Summary
# =============================================================================

def t1_f04_01(w: Path) -> Tuple[bool, str]:
    ap_bin = ec.PROBES.get_apmem_probe()
    res = ec.run_json_cmd([str(ap_bin), "sec0"])
    wrap_bin = w / "apmem_wrap.bin"
    wres = ec.run_json_cmd([str(ap_bin), "wrap", str(wrap_bin)])
    raw = wrap_bin.read_bytes()
    parsed = ec.parse_apmem_state(raw)
    sec0 = parsed.get("sec0") or {}
    slots = parsed.get("slots") or []
    ok = (
        res.get("chg1") == 1
        and res.get("valid1") == 1
        and res.get("raw") == [10, 2, 3]
        and res.get("got1") == [10, 2, 3]
        and wres.get("seq_a") == 0
        and wres.get("seq_b") == 0
        and wres.get("slot_seq") == 0
        and wres.get("slot_pos") == 222
        and sec0.get("seq") == 0
        and sec0.get("total_chapters") == 10
        and sec0.get("done_chapters") == 3
        and sec0.get("cur_chapter_1based") == 4
        and len(slots) == 1
        and slots[0].get("lsec") == wres.get("lsec")
        and slots[0].get("hash") == ec.apmem_name_hash("04.wav")
        and slots[0].get("size_tag") == 500
        and slots[0].get("pos") == 222
        and slots[0].get("stamp") == 2
    )
    return ok, f"res={res}, wres={wres}, parsed={parsed}"


def t1_f04_02(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "sec0"])
    ok = res.get("focus_match") == 1 and res.get("focus_nul") == 0 and res.get("got2") == [135, 134, 135]
    return ok, f"res={res}"


def t1_f04_03(w: Path) -> Tuple[bool, str]:
    img = w / "f04_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Author/BookA", "01.wav", wav)
    b.write_bytes("/audiobooks/Author/BookB", "01.wav", wav)
    ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "save_summary", str(img), "/audiobooks/Author/BookB", "10", "10", "10"])
    ec.PROBES.get_m2_struct_probe()  # gated on M2+
    evs = (
        _press_seq("RIGHT", 2300)
        + ["mark_reads:pre_open@2480"]
        + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600)
        + ["mark_reads:after_open@2700", "snap:b0@2710"]
        + _press_seq("RIGHT", 2800)
        + ["mark_reads:after_nav@3000", "snap:b1@3010"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3100)
    marks = {m["tag"]: m for m in sim["marks"]}
    open_cls = {
        k: marks["after_open"]["cls"][k] - marks["pre_open"]["cls"][k]
        for k in marks["pre_open"]["cls"]
    }
    nav_delta = marks["after_nav"]["reads"] - marks["after_open"]["reads"]
    footers = [s["footer"].lower() for s in sim["snaps"]]
    ok = (
        all(s["scr"] == 3 for s in sim["snaps"])
        and any("finished" in ft for ft in footers)
        and open_cls.get("apmem0", 0) > 0
        and open_cls.get("apmem_tail", -1) == 0
        and nav_delta == 0
    )
    return ok, f"scrs={[s['scr'] for s in sim['snaps']]}, footers={footers}, open_cls={open_cls}, nav_delta={nav_delta}"


def t1_f04_04(w: Path) -> Tuple[bool, str]:
    img = w / "f04_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for i in range(1, 11):
        b.write_bytes("/audiobooks/Author/BookC", f"{i:02d}.wav", wav)
    ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "save_summary", str(img), "/audiobooks/Author/BookC", "10", "2", "3"])
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300)
        + ["mark_reads:pre_open@2480"]
        + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600)
        + ["mark_reads:after_open@2740", "snap:root@2750"]
        + _press_seq("LEFT", 2820)
        + ["mark_reads:after_nav@3000"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3050)
    marks = {m["tag"]: m for m in sim["marks"]}
    open_cls = {
        k: marks["after_open"]["cls"][k] - marks["pre_open"]["cls"][k]
        for k in marks["pre_open"]["cls"]
    }
    nav_delta = marks["after_nav"]["reads"] - marks["after_open"]["reads"]
    ft = sim["snaps"][0]["footer"]
    ok = (
        sim["snaps"][0]["scr"] == 3
        and "ch 3 of 10" in ft.lower()
        and open_cls.get("apmem0", 0) > 0
        and open_cls.get("apmem_tail", -1) == 0
        and nav_delta == 0
    )
    return ok, f"scr={sim['snaps'][0]['scr']}, footer={ft!r}, open_cls={open_cls}, nav_delta={nav_delta}"


def t1_f04_05(w: Path) -> Tuple[bool, str]:
    img = w / "f04_05.img"
    out_img = w / "f04_05_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    # 10 chapters (each 1s so ch3 plays to EOF cleanly within simulation!)
    wav = ec.build_pcm_wav(1.0)
    for i in range(1, 11):
        b.write_bytes("/audiobooks/Author/BookC", f"{i:02d}.wav", wav)
    p = ec.PROBES.get_apmem_probe()
    ec.run_json_cmd([str(p), "save_load_pos", str(img), "/audiobooks/Author/BookC", "01.wav", str(len(wav)), str(0xFFFFFFFF)])
    ec.run_json_cmd([str(p), "save_load_pos", str(img), "/audiobooks/Author/BookC", "02.wav", str(len(wav)), str(0xFFFFFFFF)])
    ec.run_json_cmd([str(p), "save_summary", str(img), "/audiobooks/Author/BookC", "10", "2", "3"])
    ec.PROBES.get_m2_struct_probe()
    # Open Books -> enter BookC -> select ch3 -> press OK -> let 1s play to EOF & advance to ch4
    evs = (
        _press_seq("RIGHT", 2300)
        + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600)
        + _press_seq("ENTER", 2700)
        + _press_seq("RIGHT", 2900)
        + _press_seq("RIGHT", 3100)
        + _press_seq("ENTER", 3300)
    )
    ec.run_fw_sim(img, events=evs, end_ms=5000, out_img=out_img)
    sum_after = ec.run_json_cmd([str(p), "load_summary", str(out_img), "/audiobooks/Author/BookC"])
    rc_f, _, err_f = ec.fsck_exfat(out_img)
    ok = sum_after.get("got") == [10, 3, 4] and rc_f == 0
    return ok, f"summary_after={sum_after}, fsck={rc_f} {err_f}"


# =============================================================================
# Feature #5: persist.c last_loc.bin v2 + v1 Fallback
# =============================================================================

def t1_f05_01(w: Path) -> Tuple[bool, str]:
    img = w / "f05_01.img"
    ec.ExfatImageBuilder(img, size_mb=8)
    res = ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "roundtrip_v2", str(img)])
    ok = (
        res.get("sizeof_v2") == 720
        and res.get("sizeof_cur") == 236
        and res.get("file_size") == 720
        and res.get("rc_save") == 0
        and res.get("rc_load") == 0
        and res.get("active_lib") == 1
        and res["lib0"]["res"] == 42
        and res["lib1"]["res"] == 928
        and res["lib1"]["idx"] == 3
        and res["lib1"]["tot"] == 10
        and res["lib2"]["shuf"] == 1
    )
    return ok, f"res={res}"


def t1_f05_02(w: Path) -> Tuple[bool, str]:
    img = w / "f05_02.img"
    ec.ExfatImageBuilder(img, size_mb=8)
    res = ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "roundtrip_v2", str(img)])
    ok = res.get("rc_load") == 0 and res["lib2"]["res"] == 0
    return ok, f"lib2={res.get('lib2')}"


def t1_f05_03(w: Path) -> Tuple[bool, str]:
    img = w / "f05_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    ofl1 = ec.build_ofl1(1, 928, "03.wav", "/audiobooks/S/J")
    b.write_bytes("/cassini", "last_loc.bin", ofl1)
    res = ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "load_v2", str(img)])
    ok = (
        res.get("rc_load") == 0
        and res.get("active_lib") == 1
        and res.get("lib1_val") == 1
        and res.get("lib1_res") == 928
        and res.get("lib1_dir") == "/audiobooks/S/J"
        and res.get("lib1_fn") == "03.wav"
    )
    return ok, f"res={res}"


def t1_f05_04(w: Path) -> Tuple[bool, str]:
    img1 = w / "f05_04a.img"
    b1 = ec.ExfatImageBuilder(img1, size_mb=8)
    b1.write_bytes("/cassini", "last_loc.bin", ec.build_ofl1(1, 55, "REC_0001.wav", "/record"))
    r1 = ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "load_v2", str(img1)])

    img2 = w / "f05_04b.img"
    b2 = ec.ExfatImageBuilder(img2, size_mb=8)
    b2.write_bytes("/cassini", "last_loc.bin", ec.build_ofl1(1, 77, "01.wav", "/music/M/A"))
    r2 = ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "load_v2", str(img2)])
    ok = (
        r1.get("active_lib") == 0 and r1.get("lib0_val") == 1 and r1.get("lib0_res") == 55
        and r2.get("active_lib") == 2 and r2.get("lib2_val") == 1 and r2.get("lib2_res") == 0
    )
    return ok, f"r1={r1}, r2={r2}"


def t1_f05_05(w: Path) -> Tuple[bool, str]:
    img = w / "f05_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/cassini", "last_loc.tmp", b"STALE_GARBAGE" * 10)
    res = ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "roundtrip_v2", str(img)])
    entries = ec.run_json_cmd([str(ec.PROBES.get_exfat_probe()), "list", str(img), "/cassini"])
    names = [e["name"] for e in entries]
    rc_f, _, err_f = ec.fsck_exfat(img)
    ok = res.get("rc_save") == 0 and "last_loc.tmp" not in names and "last_loc.bin" in names and rc_f == 0
    return ok, f"names={names}, fsck={rc_f} {err_f}"


# =============================================================================
# Feature #6: Zero-g_file_dirs & MENU_MAX_FILES=160
# =============================================================================

def _check_elf_bss_hi(elf_path: Path, bt: int = 0) -> Tuple[bool, str]:
    return ec.check_elf_bss_hi(elf_path, bt=bt)


def t1_f06_01(w: Path) -> Tuple[bool, str]:
    lld, _ = ec.find_arm_and_wasm_linkers()
    if not lld:
        return False, "ld.lld missing: cannot verify ARM ELF build provenance"
    ok_all = True
    msgs = []
    for bt in (1, 0):
        bdir = w / f"arm_bt{bt}"
        res = subprocess.run(
            ["make", "-C", str(ec.OPEN_FW_DIR), f"BT={bt}", f"LLD={lld}", f"BUILD_DIR={bdir}", f"{bdir}/xip.bin"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=300.0,
        )
        if res.returncode != 0:
            return False, f"BT={bt} build failed: {res.stderr[-200:]}"
        ok, msg = _check_elf_bss_hi(bdir / "open_fw.elf", bt=bt)
        ok_all = ok_all and ok
        msgs.append(f"BT={bt}: {msg}")
    return ok_all, "; ".join(msgs)


def t1_f06_02(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_m2_struct_probe())])
    ok = (
        res.get("sizeof_entry", 999) <= 88
        and res.get("sizeof_wav_loc") == 12
        and res.get("menu_max_files") == 160
        and res.get("menu_dir_cap") == 160
        and res.get("sizeof_shuffle") == 12
        and res.get("bit31_ok") == 1
    )
    return ok, f"m2_struct={res}"


def t1_f06_03(w: Path) -> Tuple[bool, str]:
    img = w / "f06_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav = ec.build_pcm_wav(1.0)
    for i in range(1, 136):
        b.write_bytes("/audiobooks/Tolstoy/War and Peace", f"{i:03d}.wav", wav)
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + ["snap:ch@2950"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3050)
    snap = sim["snaps"][0]
    ok = snap["fc"] == 135
    return ok, f"file_count={snap['fc']}"


def t1_f06_04(w: Path) -> Tuple[bool, str]:
    img = w / "f06_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Austen/Emma", "01.wav", wav)
    b.write_bytes("/audiobooks/Austen/Persuasion", "01.wav", wav)
    b.write_bytes("/audiobooks/Melville/Moby Dick", "01.wav", wav)
    b.write_bytes("/audiobooks/Pinocchio", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    # Open Books -> Austen -> Emma -> BACK twice -> VOL_DOWN to Other/Pinocchio -> enter Pinocchio
    evs = (
        _press_seq("RIGHT", 2300)
        + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600)
        + _press_seq("ENTER", 2700)
        + ["snap:emma@2900"]
        + _press_seq("BACK", 3000) + _press_seq("BACK", 3100)
        + _press_seq("VOL_DOWN", 3200)
        + _press_seq("VOL_DOWN", 3400)
        + _press_seq("ENTER", 3500) + _press_seq("ENTER", 3650)
        + ["snap:pino@3800"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3950)
    s_emma, s_pino = sim["snaps"][0], sim["snaps"][1]
    ok = "Emma" in s_emma["title"] and s_emma["fc"] == 1 and "Pinocchio" in s_pino["title"] and s_pino["fc"] == 1
    return ok, f"emma={s_emma['title']}:{s_emma['fc']}, pino={s_pino['title']}:{s_pino['fc']}"


def t1_f06_05(w: Path) -> Tuple[bool, str]:
    img = w / "f06_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(3.0))
    ec.PROBES.get_m2_struct_probe()
    # Verify non-contiguous/large cluster file metadata & playback works
    evs = _press_seq("ENTER", 2300) + _press_seq("ENTER", 2550) + ["snap:play@2800"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=2950)
    snap = sim["snaps"][0]
    ok = snap["scr"] == 4 and sim["files"][0]["dur"] == 3
    return ok, f"scr={snap['scr']}, files={sim['files']}"


# =============================================================================
# Feature #7: 2-Level Iterative Library Scan
# =============================================================================

def t1_f07_01(w: Path) -> Tuple[bool, str]:
    img = w / "f07_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav = ec.build_pcm_wav(1.0)
    books = [("A1", "B1", 10), ("A1", "B2", 10), ("A2", "B3", 10), ("A3", "B4", 10), ("A4", "B5", 6), ("A4", "B6", 6)]
    for au, bk, chs in books:
        for c in range(1, chs + 1):
            b.write_bytes(f"/audiobooks/{au}/{bk}", f"{c:02d}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, events=_press_seq("RIGHT", 2300) + ["snap:home_books@2500"], end_ms=2600)
    d1 = sim["snaps"][0]["home_d1"][2]
    ok = sim["books_count"] == 6 and ("6" in d1 and "4" in d1)
    return ok, f"books_count={sim['books_count']}, home_books_d1={d1!r}"


def t1_f07_02(w: Path) -> Tuple[bool, str]:
    img = w / "f07_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=32)
    wav = ec.build_pcm_wav(0.5)
    # 5 artists, 21 albums, 248 tracks
    album_tracks = [12] * 18 + [10, 10, 12]  # 216 + 32 = 248
    for idx, cnt in enumerate(album_tracks):
        art = f"Artist{(idx % 5) + 1}"
        alb = f"Album{idx + 1:02d}"
        for t in range(1, cnt + 1):
            b.write_bytes(f"/music/{art}/{alb}", f"{t:02d}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, events=_press_seq("RIGHT", 2300) + ["snap:home_music@2500"], end_ms=2600)
    d1 = sim["snaps"][0]["home_d1"][2]
    ok = sim["music_count"] > 0 and "248" in d1 and "21" in d1
    return ok, f"music_count={sim['music_count']}, home_music_d1={d1!r}"


def t1_f07_03(w: Path) -> Tuple[bool, str]:
    img = w / "f07_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav = ec.build_pcm_wav(0.5)
    for i in range(1, 61):
        b.write_bytes(f"/music/Artist{i:02d}/Album{i:02d}", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, events=_press_seq("RIGHT", 2300) + ["snap:home_music@2500"], end_ms=2600)
    d1 = sim["snaps"][0]["home_d1"][2]
    ok = sim["music_count"] >= 60 and "60" in d1
    return ok, f"music_count={sim['music_count']}, d1={d1!r}"


def t1_f07_04(w: Path) -> Tuple[bool, str]:
    img1 = w / "f07_04a.img"
    b1 = ec.ExfatImageBuilder(img1, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b1.write_bytes("/audiobooks/A1/B1", "01.wav", wav)

    img2 = w / "f07_04b.img"
    shutil.copyfile(img1, img2)
    # Populate img2 cleanly via exfat probe
    b2_probe = ec.PROBES.get_exfat_probe()
    with open(w / "w.wav", "wb") as f:
        f.write(wav)
    # Use ExfatImageBuilder on img2 directly? Create fresh img2 with 2 books + 1 music album!
    b2 = ec.ExfatImageBuilder(img2, size_mb=8)
    b2.write_bytes("/audiobooks/A1/B1", "01.wav", wav)
    b2.write_bytes("/audiobooks/A2/B2", "01.wav", wav)
    b2.write_bytes("/music/Art1/Alb1", "01.wav", wav)
    _ = b2_probe

    ec.PROBES.get_m2_struct_probe()
    evs = (
        ["snap:boot@2300"]
        + ["vbus:1@2400"]
        + [f"swap_img:{img2}@2800"]
        + _hold_seq("BACK", 3000, 700)
        + ["vbus:0@3800", "snap:after@4200"]
    )
    sim = ec.run_fw_sim(img1, events=evs, end_ms=4300)
    s0, s1 = sim["snaps"][0], sim["snaps"][1]
    ok = s0["books"] == 1 and s0["music"] == 0 and s0["vis_n"] == 5 and s1["books"] == 2 and s1["music"] >= 1 and s1["vis_n"] == 6
    return ok, f"before=({s0['books']},{s0['music']},{s0['vis_n']}), after=({s1['books']},{s1['music']},{s1['vis_n']})"


def t1_f07_05(w: Path) -> Tuple[bool, str]:
    img = w / "f07_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for sysd in ("DBROOT", "LOST.DIR", "$RECYCLE.BIN", "System Volume Information", ".hidden"):
        b.write_bytes(f"/audiobooks/{sysd}/Book", "x.wav", wav)
    b.write_bytes("/audiobooks/RealAuthor/RealBook", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, end_ms=2500)
    ok = sim["books_count"] == 1
    return ok, f"books_count={sim['books_count']}"


# =============================================================================
# Feature #8: Books & Music Other / Loose Fallback
# =============================================================================

def t1_f08_01(w: Path) -> Tuple[bool, str]:
    img = w / "f08_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Austen/Emma", "01.wav", wav)
    b.write_bytes("/audiobooks/Pinocchio", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:root@2700"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=2850)
    names = [f["fn"] for f in sim["files"]]
    ok = names == ["Austen", "Other"] and sim["snaps"][0]["fc"] == 2
    return ok, f"names={names}"


def t1_f08_02(w: Path) -> Tuple[bool, str]:
    img = w / "f08_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Austen/Emma", "01.wav", wav)
    b.write_bytes("/audiobooks", "ShortStory.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("RIGHT", 2620) + _press_seq("ENTER", 2740)
    sim = ec.run_fw_sim(img, events=evs, end_ms=2850)
    names = [f["fn"] for f in sim["files"]]
    ok = names == ["ShortStory.wav"]
    return ok, f"names={names}"


def t1_f08_03(w: Path) -> Tuple[bool, str]:
    img = w / "f08_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/music/Test Artist/Live Set 01", "01.wav", wav)
    b.write_bytes("/music/Compilation", "01.wav", wav)
    b.write_bytes("/music", "song1.wav", wav)
    b.write_bytes("/music", "song2.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:root@2700"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=2850)
    names = [f["fn"] for f in sim["files"]]
    ok = (
        len(names) >= 6
        and "Shuffle" in names[0]
        and "Test Artist" in names[1]
        and "Live Set 01" in names[2]
        and "Other" in names[3]
        and "Compilation" in names[4]
        and "Loose" in names[5]
    )
    return ok, f"names={names}"


def t1_f08_04(w: Path) -> Tuple[bool, str]:
    img = w / "f08_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/EmptyAuthor/EmptyBook", "README.html", b"<html></html>")
    b.write_bytes("/audiobooks/EmptyAuthor/EmptyBook", "notes.txt", b"hello")
    b.write_bytes("/audiobooks/RealAuthor/RealBook", "01.wav", ec.build_pcm_wav(1.0))
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, events=_press_seq("RIGHT", 2300) + ["snap:hb@2500"], end_ms=2600)
    d1 = sim["snaps"][0]["home_d1"][2]
    ok = sim["books_count"] == 1 and "1" in d1
    return ok, f"books_count={sim['books_count']}, d1={d1!r}"


def t1_f08_05(w: Path) -> Tuple[bool, str]:
    img = w / "f08_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Empty/Sub", "README.html", b"<html></html>")
    b.write_bytes("/music/Empty/Sub", "README.html", b"<html></html>")
    sim = ec.run_fw_sim(img, events=["snap:home@2300"], end_ms=2450)
    snap = sim["snaps"][0]
    ok = sim["books_count"] == 0 and sim["music_count"] == 0 and snap["vis_n"] == 4
    return ok, f"vis_n={snap['vis_n']}, books={sim['books_count']}, music={sim['music_count']}"


# =============================================================================
# Feature #9: /record + /record-ns Merged Files
# =============================================================================

def t1_f09_01(w: Path) -> Tuple[bool, str]:
    img = w / "f09_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/record", "REC_1.wav", wav, dos_ts(2026, 11, 10, 12, 0))
    b.write_bytes("/record-ns", "Ext_2.wav", wav, dos_ts(2026, 11, 12, 12, 0))
    b.write_bytes("/record", "REC_3.wav", wav, dos_ts(2026, 11, 14, 12, 0))
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300) + ["snap:files@2550"], end_ms=2650)
    names = [f["fn"] for f in sim["files"]]
    ok = names == ["REC_3.wav", "Ext_2.wav", "REC_1.wav"]
    return ok, f"names={names}"


def t1_f09_02(w: Path) -> Tuple[bool, str]:
    img = w / "f09_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/record/subdir", "nested.wav", wav)
    b.write_bytes("/record-ns/sub", "a.wav", wav)
    b.write_bytes("/record", "REC_1.wav", wav)
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300) + ["snap:files@2550"], end_ms=2650)
    names = [f["fn"] for f in sim["files"]]
    dirs = [f["dir"] for f in sim["files"]]
    ok = names == ["REC_1.wav"] and all(d == 0 for d in dirs)
    return ok, f"names={names}, dirs={dirs}"


def t1_f09_03(w: Path) -> Tuple[bool, str]:
    img = w / "f09_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    cwx = ec.build_cwx1([(0, 400, 0, 1, "hello")])
    b.write_bytes("/record", "REC_1.wav", wav, dos_ts(2026, 11, 15, 10, 0))
    b.write_bytes("/record", "REC_1.cwx", cwx, dos_ts(2026, 11, 15, 10, 0))
    b.write_bytes("/record-ns", "Ext_1.wav", wav, dos_ts(2026, 11, 14, 10, 0))
    b.write_bytes("/record-ns", "Ext_1.cwx", cwx, dos_ts(2026, 11, 14, 10, 0))
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300) + ["snap:files@2550"], end_ms=2650)
    files = sim["files"]
    ok = (
        len(files) == 2
        and files[0]["fn"] == "REC_1.wav" and files[0]["rec"] == 1 and files[0]["tr"] == 1
        and files[1]["fn"] == "Ext_1.wav" and files[1]["rec"] == 0 and files[1]["tr"] == 1
    )
    return ok, f"files={files}"


def t1_f09_04(w: Path) -> Tuple[bool, str]:
    img = w / "f09_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/record", "REC_1.wav", wav)
    b.write_bytes("/record-ns", "Ext_1.wav", wav)
    res = ec.run_json_cmd([str(ec.PROBES.get_xrec_probe()), "ls_and_put", str(img), "Ext_1.cwx"])
    ls = res.get("ls", "")
    ls_t = res.get("ls_t", "")
    put_r = res.get("put_reply", "")
    ok = (
        "REC_1.wav" in ls and "Ext_1.wav" not in ls
        and "REC_1.wav" in ls_t and "Ext_1.wav" not in ls_t
        and "ERR,NOENT" in put_r
    )
    return ok, f"res={res}"


def t1_f09_05(w: Path) -> Tuple[bool, str]:
    img = w / "f09_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record-ns", "Standup_12_Nov.wav", ec.build_pcm_wav(2.0))
    b.write_bytes("/record-ns", "Standup_12_Nov.cwx", ec.build_cwx1([(0, 800, 0, 1, "Standup")]))
    evs = _press_seq("ENTER", 2300) + ["snap:files@2500"] + _press_seq("ENTER", 2650) + ["snap:play@2900"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3050)
    s_files, s_play = sim["snaps"][0], sim["snaps"][1]
    r0 = s_files["rows"][0]
    ok = "Standup" in r0["n"] and r0["b"] == "T" and s_play["scr"] == 4
    return ok, f"row0={r0}, play_scr={s_play['scr']}"


# =============================================================================
# Feature #10: str_natcmp_ci & Safe Title Stripping
# =============================================================================

def _open_book_and_collect_rows(img: Path, n_items: int) -> Tuple[List[str], List[str]]:
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + ["snap:r0@2900"]
    t = 3050
    for idx in range(1, n_items):
        evs += _press_seq("RIGHT", t) + [f"snap:r{idx}@{t + 120}"]
        t += 200
    sim = ec.run_fw_sim(img, events=evs, end_ms=t + 100)
    raw_fns = [f["fn"] for f in sim["files"]]
    disp = []
    for i, s in enumerate(sim["snaps"]):
        sel_rel = s["sel"] - s["scroll"]
        if 0 <= sel_rel < 3:
            disp.append(s["rows"][sel_rel]["n"])
    return raw_fns, disp


def t1_f10_01(w: Path) -> Tuple[bool, str]:
    img = w / "f10_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for fn in ("10_End.wav", "2_Mid.wav", "1_Start.wav", "a10.wav", "A2.wav"):
        b.write_bytes("/audiobooks/Author/NatSort", fn, wav)
    ec.PROBES.get_m2_struct_probe()
    raw_fns, _ = _open_book_and_collect_rows(img, 5)
    want = ["1_Start.wav", "2_Mid.wav", "10_End.wav", "A2.wav", "a10.wav"]
    return raw_fns == want, f"got={raw_fns}, want={want}"


def t1_f10_02(w: Path) -> Tuple[bool, str]:
    img = w / "f10_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for fn in ("01_Jekyll_Hyde_Story_of_the_Door.wav", "02_Jekyll_Hyde_Search_for_Mr_Hyde.wav"):
        b.write_bytes("/audiobooks/Stevenson/Jekyll_Hyde", fn, wav)
    ec.PROBES.get_m2_struct_probe()
    _, disp = _open_book_and_collect_rows(img, 2)
    ok = disp == ["Story of the Door", "Search for Mr Hyde"]
    return ok, f"disp={disp}"


def t1_f10_03(w: Path) -> Tuple[bool, str]:
    img = w / "f10_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for fn in ("01 - Jekyll Hyde - Story of the Door.wav", "02 - Jekyll Hyde - Search for Mr Hyde.wav"):
        b.write_bytes("/audiobooks/Stevenson/Jekyll Hyde", fn, wav)
    ec.PROBES.get_m2_struct_probe()
    _, disp = _open_book_and_collect_rows(img, 2)
    ok = disp == ["Story of the Door", "Search for Mr Hyde"]
    return ok, f"disp={disp}"


def t1_f10_04(w: Path) -> Tuple[bool, str]:
    img = w / "f10_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for fn in ("01 Take One A.wav", "02 Take One Final.wav"):
        b.write_bytes("/music/Artists/Singles", fn, wav)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("RIGHT", 2700) + _press_seq("ENTER", 2900) + ["snap:t0@3100"] + _press_seq("RIGHT", 3250) + ["snap:t1@3450"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3550)
    disp = [sim["snaps"][0]["rows"][0]["n"], sim["snaps"][1]["rows"][1]["n"]]
    ok = disp == ["Take One A", "Take One Final"]
    return ok, f"disp={disp}"


def t1_f10_05(w: Path) -> Tuple[bool, str]:
    img = w / "f10_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for fn in ("Chapter 1.wav", "Chapter 2.wav"):
        b.write_bytes("/audiobooks/Author/Book", fn, wav)
    ec.PROBES.get_m2_struct_probe()
    _, disp = _open_book_and_collect_rows(img, 2)
    ok = disp == ["Chapter 1", "Chapter 2"]
    return ok, f"disp={disp}"


# =============================================================================
# Feature #11: 12-Byte Feistel Shuffle all
# =============================================================================

def _make_25_track_music_img(img: Path) -> None:
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav = ec.build_pcm_wav(1.0)
    counts = [7, 6, 6, 6]
    for a_i, cnt in enumerate(counts):
        for t in range(1, cnt + 1):
            b.write_bytes(f"/music/Artist{a_i+1}/Album{a_i+1}", f"{t:02d}_TrackA{a_i+1}T{t:02d}.wav", wav)


def t1_f11_01(w: Path) -> Tuple[bool, str]:
    img = w / "f11_01.img"
    _make_25_track_music_img(img)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    # Enter Music -> sel=0 ("Shuffle all") -> ENTER -> step NEXT 24 times (<350ms release edge)
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2750) + ["snap:s0@3000"]
    t = 3150
    for i in range(1, 25):
        evs += _press_seq("RIGHT", t, 60) + [f"snap:s{i}@{t + 160}"]
        t += 220
    sim = ec.run_fw_sim(img, events=evs, end_ms=t + 100)
    played = [s["player_date"] for s in sim["snaps"]]
    ok = (
        len(sim["snaps"]) == 25
        and all(s["scr"] == 4 and len(s["player_date"]) > 0 for s in sim["snaps"])
        and len(set(played)) == 25
    )
    return ok, f"unique={len(set(played))}/25, scrs={ {s['scr'] for s in sim['snaps']} }"


def t1_f11_02(w: Path) -> Tuple[bool, str]:
    img = w / "f11_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for t in range(1, 5):
        b.write_bytes("/music/Artist1/Album1", f"{t:02d}_Song{t}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2750) + ["snap:c0@2950"]
    t = 3100
    for i in range(1, 8):
        evs += _press_seq("RIGHT", t, 60) + [f"snap:c{i}@{t + 140}"]
        t += 200
    sim = ec.run_fw_sim(img, events=evs, end_ms=t + 100)
    titles = [s["player_date"] for s in sim["snaps"]]
    ok = (
        len(sim["snaps"]) == 8
        and all(s["scr"] == 4 and len(s["player_date"]) > 0 for s in sim["snaps"])
        and len(set(titles[:4])) == 4
        and len(set(titles[4:8])) == 4
    )
    return ok, f"cycle1={titles[:4]}, cycle2={titles[4:8]}"


def t1_f11_03(w: Path) -> Tuple[bool, str]:
    img = w / "f11_03.img"
    _make_25_track_music_img(img)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = (
        _press_seq("RIGHT", 2300)
        + _press_seq("ENTER", 2500)
        + _press_seq("ENTER", 2750)
        + ["snap:c0@2950"]
        + _press_seq("RIGHT", 3100, 60) + ["snap:c1@3260"]
        + _press_seq("RIGHT", 3350, 60) + ["snap:c2@3510"]
        + _press_seq("RIGHT", 3600, 60) + ["snap:c3@3760"]
        + _press_seq("LEFT", 3850, 60) + ["snap:b2@4010"]
        + _press_seq("LEFT", 4100, 60) + ["snap:b1@4260"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=4400)
    snaps = {s["tag"]: s["player_date"] for s in sim["snaps"]}
    ok = (
        len(sim["snaps"]) == 6
        and all(s["scr"] == 4 and len(s["player_date"]) > 0 for s in sim["snaps"])
        and len({snaps[k] for k in ("c0", "c1", "c2", "c3")}) == 4
        and snaps.get("b2") == snaps.get("c2")
        and snaps.get("b1") == snaps.get("c1")
    )
    return ok, f"snaps={snaps}"


def t1_f11_04(w: Path) -> Tuple[bool, str]:
    img = w / "f11_04.img"
    _make_25_track_music_img(img)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:mroot@2750"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=2850)
    s = sim["snaps"][0]
    ok = s["sel"] == 0 and "Shuffle" in s["rows"][0]["n"] and "25" in s["footer"]
    return ok, f"sel={s['sel']}, row0={s['rows'][0]}, footer={s['footer']!r}"


def t1_f11_05(w: Path) -> Tuple[bool, str]:
    img = w / "f11_05.img"
    out_img = w / "f11_05_out.img"
    _make_25_track_music_img(img)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = (
        _press_seq("RIGHT", 2300)
        + _press_seq("ENTER", 2500)
        + _press_seq("ENTER", 2750)
        + ["snap:shuf_play@2950"]
        + _press_seq("BACK", 3100)
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3400, out_img=out_img)
    loc = ec.run_json_cmd([str(ec.PROBES.get_exfat_probe()), "read", str(out_img), "/cassini/last_loc.bin", str(w / "loc.bin")], check=False)
    _ = loc
    p_res = ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "load_v2", str(out_img)], check=False)
    ofl2_raw = (w / "loc.bin").read_bytes() if (w / "loc.bin").exists() else b""
    parsed = ec.parse_ofl2(ofl2_raw) if len(ofl2_raw) == 720 else {}
    sp = sim["snaps"][0] if sim.get("snaps") else {}
    ok = bool(
        sp.get("scr") == 4
        and "\ue005" in sp.get("play_bar_l", "")
        and len(sp.get("player_date", "")) > 0
        and parsed
        and parsed["libs"][2]["valid"] == 1
        and parsed["libs"][2]["shuffle"] == 1
        and parsed["libs"][2]["resume_sec"] == 0
    )
    return ok, f"sp={sp.get('scr')}/{sp.get('play_bar_l')!r}, ofl2_lib2={parsed.get('libs', [None,None,None])[2]}, p_res={p_res}"


# =============================================================================
# Feature #12: List Keys (PREV/NEXT, VOL+/VOL-, Hold OK)
# =============================================================================

def t1_f12_01(w: Path) -> Tuple[bool, str]:
    img = w / "f12_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Austen/Emma", "01.wav", wav)
    b.write_bytes("/audiobooks/Austen/Persuasion", "01.wav", wav)
    b.write_bytes("/audiobooks/Melville/Moby Dick", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    # NEXT stops at the last book of the selected author.
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600)
        + _press_seq("RIGHT", 2700) + ["snap:at_pers@2900"]
        + _press_seq("RIGHT", 3000) + ["snap:at_end@3200"]
        + _press_seq("LEFT", 3300) + ["snap:back_emma@3500"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3650)
    s0, s1, s2 = sim["snaps"]
    ok = [s0["sel"], s1["sel"], s2["sel"]] == [1, 1, 0] and s1["fc"] == 2
    return ok, f"sels={[s0['sel'], s1['sel'], s2['sel']]}"


def t1_f12_02(w: Path) -> Tuple[bool, str]:
    img = w / "f12_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Austen/Emma", "01.wav", wav)
    b.write_bytes("/audiobooks/Austen/Persuasion", "01.wav", wav)
    b.write_bytes("/audiobooks/Melville/Moby Dick", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("VOL_DOWN", 2700) + ["snap:mel@2900"]
        + _press_seq("VOL_UP", 3000) + ["snap:aus@3200"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3350)
    s_mel, s_aus = sim["snaps"]
    ok = s_mel["scroll"] == 0 and s_mel["sel"] == 1 and s_aus["scroll"] == 0 and s_aus["sel"] == 0
    return ok, f"mel=({s_mel['scroll']},{s_mel['sel']}), aus=({s_aus['scroll']},{s_aus['sel']})"


def t1_f12_03(w: Path) -> Tuple[bool, str]:
    img = w / "f12_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for i in range(1, 21):
        b.write_bytes("/audiobooks/Author/Book", f"{i:02d}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700)
        + _press_seq("RIGHT", 2900) + _press_seq("RIGHT", 3100) + ["snap:s2@3250"]
        + _press_seq("VOL_DOWN", 3350) + ["snap:s7@3500"]
        + _press_seq("VOL_DOWN", 3600) + ["snap:s12@3750"]
        + _press_seq("VOL_UP", 3850) + ["snap:b7@4000"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=4150)
    sels = [s["sel"] for s in sim["snaps"]]
    ok = sels == [2, 7, 12, 7]
    return ok, f"sels={sels}"


def t1_f12_04(w: Path) -> Tuple[bool, str]:
    img = w / "f12_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(3.0)
    for i in range(1, 16):
        b.write_bytes("/music/Artist/Album", f"{i:02d}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    # Enter Music -> Album -> check VOL_DOWN 80ms debounce + Hold RIGHT repeat -> release -> check >=80ms idle
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("RIGHT", 2700) + _press_seq("ENTER", 2900)
        + ["mark_reads:vd0@3090"]
        + _press_seq("VOL_DOWN", 3100, 40)
        + ["mark_reads:vd40@3175", "key:RIGHT@3185", "mark_reads:rep_start@3220", "key:NONE@4050", "mark_reads:rep_end@4060", "mark_reads:after_idle@4220"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=4320)
    marks = {m["tag"]: m for m in sim["marks"]}
    during_jump_rep = (marks["vd40"]["reads"] - marks["vd0"]["reads"]) + (marks["rep_end"]["reads"] - marks["rep_start"]["reads"])
    after_idle = marks["after_idle"]["reads"] - marks["rep_end"]["reads"]
    idle_cls = {
        k: marks["after_idle"]["cls"][k] - marks["rep_end"]["cls"][k]
        for k in marks["rep_end"]["cls"]
    }
    ok = (
        during_jump_rep == 0
        and after_idle > 0
        and idle_cls.get("wav_hdr") == 1
        and idle_cls.get("wav_data") == 0
    )
    return ok, f"during_jump_rep={during_jump_rep}, after_idle={after_idle}, idle_cls={idle_cls}"


def t1_f12_05(w: Path) -> Tuple[bool, str]:
    img = w / "f12_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/record", "REC_0001.wav", wav)
    b.write_bytes("/audiobooks/Author/Book", "01.wav", wav)
    b.write_bytes("/music/Artist/Album", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()

    # Files: Hold OK >= 600ms -> UI_SCR_DELETE (5)
    sim_f = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300) + _hold_seq("ENTER", 2500, 750) + ["snap:del@3300"], end_ms=3400)
    # Books chapter: Hold OK >= 600ms -> stays UI_SCR_FILES (3)
    sim_b = ec.run_fw_sim(
        img,
        events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _hold_seq("ENTER", 2900, 750) + ["snap:nodel@3700"],
        end_ms=3800,
    )
    ok = sim_f["snaps"][0]["scr"] == 5 and sim_b["snaps"][0]["scr"] == 3
    return ok, f"files_scr={sim_f['snaps'][0]['scr']}, books_scr={sim_b['snaps'][0]['scr']}"


# =============================================================================
# Feature #13: 24 PUA Vector-Rasterized Glyphs
# =============================================================================

def t1_f13_01(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "fonts"])
    sm_ok = len(res["sm"]) == 24 and all(g["ok"] == 1 and g["w"] > 0 and g["h"] > 0 and g["adv"] > 0 for g in res["sm"])
    md_ok = len(res["md"]) == 24 and all(g["ok"] == 1 and g["w"] > 0 and g["h"] > 0 and g["adv"] > 0 for g in res["md"])
    return sm_ok and md_ok, f"sm={res['sm']}, md={res['md']}"


def t1_f13_02(w: Path) -> Tuple[bool, str]:
    py_txt = (ec.OPEN_FW_DIR / "tools" / "gen_lvgl_fonts.py").read_text(encoding="utf-8")
    m = re.search(r"EXTRA_CODEPOINTS\s*=\s*\[(.*?)\]", py_txt, re.S)
    assert m, "EXTRA_CODEPOINTS not found"
    cps = ast.literal_eval("[" + m.group(1) + "]")
    strictly_asc = all(cps[i] < cps[i + 1] for i in range(len(cps) - 1))
    has_pua = all((0xE000 + k) in cps for k in range(24))     # U+E000..U+E017 (including Pinecone and USB)

    c_txt = (ec.OPEN_FW_DIR / "src" / "ui" / "ui_fonts.c").read_text(encoding="utf-8")
    ul_matches = re.findall(r"ui_font_(sm|md|lg)_unicode_list\[\]\s*=\s*\{([^}]+)\}", c_txt, re.S)
    c_asc = len(ul_matches) == 3
    non_pua_cps = [c for c in cps if not (0xE000 <= c <= 0xE017)]
    for sz_name, blk in ul_matches:
        vals = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]+", blk)]
        want_len = len(non_pua_cps) if sz_name == "lg" else len(cps)
        if len(vals) != want_len or not all(vals[i] < vals[i + 1] for i in range(len(vals) - 1)):
            c_asc = False
    ok = strictly_asc and has_pua and c_asc
    return ok, f"py_asc={strictly_asc}, has_pua={has_pua}, ul_cnt={len(ul_matches)}, c_asc={c_asc}"


def t1_f13_03(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "home", "1", "3", "5", "0"])
    icons = [t["ic"] for t in res["tiles"] if not t["hid"]]
    ascii_bad = {"=", "§", "~", "*", "BT"}
    has_bad = any(ic in ascii_bad for ic in icons)
    # Expect PUA E000..E004 encoded in UTF-8 (\xee\x80\x80..84)
    pua_found = sum(1 for ic in icons if any(0xE000 <= ord(ch) <= 0xE006 for ch in ic))
    ok = (not has_bad) and pua_found >= 5
    return ok, f"icons={icons}, pua_found={pua_found}"


def t1_f13_04(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "fonts"])
    # Check U+E005 (SHUFFLE) and U+E006 (HP) have non-empty pixels + exist in ui_m3_probe
    shuf = [g for g in res["md"] if g["cp"] == 0xE005][0]
    hp = [g for g in res["sm"] if g["cp"] == 0xE006][0]
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    ok = shuf["ok"] == 1 and shuf["w"] > 0 and hp["ok"] == 1 and hp["w"] > 0 and "\ue005" in m3.get("shuf_l", "")
    return ok, f"shuf={shuf}, hp={hp}, shuf_l={m3.get('shuf_l')!r}"


def t1_f13_05(w: Path) -> Tuple[bool, str]:
    readelf, nm = ec.find_llvm_tools()
    lld, _ = ec.find_arm_and_wasm_linkers()
    if not lld or not nm:
        return False, f"ld.lld ({lld}) or llvm-nm ({nm}) unavailable"
    bdir = w / "arm_bt1"
    res = subprocess.run(
        ["make", "-C", str(ec.OPEN_FW_DIR), "BT=1", f"LLD={lld}", f"BUILD_DIR={bdir}", f"{bdir}/open_fw.elf"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=300.0,
    )
    elf = bdir / "open_fw.elf"
    if res.returncode != 0 or not elf.exists():
        return False, f"BT=1 build failed ({res.returncode}): {res.stderr[-200:]}"
    nm_res = subprocess.run([nm, "-S", str(elf)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0)
    if nm_res.returncode != 0:
        return False, f"llvm-nm failed ({nm_res.returncode}): {nm_res.stderr}"
    font_syms = [ln for ln in nm_res.stdout.splitlines() if "ui_font_" in ln]
    bad = [ln for ln in font_syms if " B " in ln or " b " in ln or " D " in ln or " d " in ln]
    ok = len(font_syms) >= 3 and len(bad) == 0
    return ok, f"font_syms={len(font_syms)}, non_rodata={bad}"


# =============================================================================
# Feature #14: All-Visible Home Tiles + Sync Badge + No-SD
# =============================================================================

def t1_f14_01(w: Path) -> Tuple[bool, str]:
    p = ec.PROBES.get_ui_probe(1)
    for books, music, want_n in ((0, 0, 4), (3, 0, 5), (0, 5, 5), (3, 5, 6)):
        r = ec.run_json_cmd([str(p), "home", "1", str(books), str(music), "0"])
        vis = [t for t in r["tiles"] if not t["hid"]]
        ws = [t["w"] for t in vis]
        ys = [t["y"] for t in vis]
        hs = [t["h"] for t in vis]
        want_ws = ec.home_tile_widths_oracle(want_n)
        if r["vis_n"] != want_n or ws != want_ws or any(y != 16 for y in ys) or any(h != 30 for h in hs) or r["strip_scroll_x"] != 0:
            return False, f"({books},{music}) got vis_n={r['vis_n']} ws={ws} ys={ys} hs={hs} scroll={r['strip_scroll_x']} want={want_ws}"
    return True, "4/5/6 tile geometries match exact integer widths [37..], [30,29..], [24..]"


def t1_f14_02(w: Path) -> Tuple[bool, str]:
    p = ec.PROBES.get_ui_probe(1)
    # (background, glyph) in RGB565. Library identity stays put as focus moves.
    palette = [(ec.UI_COL_TILE, ec.UI_COL_TEXT), (0x01C7, 0x0DB7), (0x4922, 0xEBE6),
               (0x3149, 0xB41E), (ec.UI_COL_TILE, ec.UI_COL_DIM), (0x1989, 0x64FF)]
    for foc in range(6):
        r = ec.run_json_cmd([str(p), "home", "1", "3", "5", str(foc)])
        for i, t in enumerate(r["tiles"]):
            if (t["bg"], t["ic_col"]) != palette[i] or (t["focus_bar"] > 0) != (i == foc):
                return False, f"foc={foc} tile {i}: {t}"
    return True, "All six tile colors are stable and only the focused tile has an underline"


def t1_f14_03(w: Path) -> Tuple[bool, str]:
    p = ec.PROBES.get_ui_probe(1)
    # 6 tiles: verify Sync mini bar & pip bounds, colors, framebuffer pixels, and hidden states
    # for both focus=5 (selected) and focus=2 (unselected).
    for foc in (5, 2):
        want_bar_y_rel = 21 if foc == 5 else 23
        cases = [
            ("xfer_dn", ["1", "3", "5", str(foc), "2", "0", "2800000", "42", "0", "0", "1"], True,  ec.UI_COL_PROGRESS,  False, 0),
            ("xfer_up", ["1", "3", "5", str(foc), "2", "1", "18000",   "50", "0", "0", "1"], True,  ec.UI_COL_PROGRESS, False, 0),
            ("unknown", ["1", "3", "5", str(foc), "2", "1", "0",       "0",  "0", "0", "1"], False, 0,               True,  ec.UI_COL_TEXT),
            ("queue",   ["1", "3", "5", str(foc), "3", "0", "0",       "0",  "2", "0", "1"], False, 0,               True,  ec.UI_COL_TEXT),
            ("conn",    ["1", "3", "5", str(foc), "1", "0", "0",       "0",  "0", "0", "1"], False, 0,               True,  ec.UI_COL_TEXT),
            ("unsync",  ["1", "3", "5", str(foc), "0", "0", "0",       "0",  "0", "3", "1"], False, 0,               True,  ec.UI_COL_AMBER),
            ("idle",    ["1", "3", "5", str(foc), "0", "0", "0",       "0",  "0", "0", "1"], False, 0,               False, 0),
        ]
        for tag, args, want_bar, want_bar_col, want_pip, want_pip_col in cases:
            r = ec.run_json_cmd([str(p), "home"] + args)
            sync_t = r["tiles"][5]
            ic = sync_t["ic"]
            if "%" in ic or "Q:" in ic or "BT" in ic:
                return False, f"foc={foc} state={tag}: overflowing/legacy ASCII sync text {ic!r} in 24px tile"
            sb = r["sync_bar"]
            sp = r["sync_pip"]
            if want_bar:
                if (
                    sb["vis"] != 1
                    or sb["w"] != 16
                    or sb["h"] != 2
                    or (sb["x"] - sync_t["x"]) != 4
                    or (sb["y"] - sync_t["y"]) != want_bar_y_rel
                    or sb["ind_col"] != want_bar_col
                    or sb["fb_px"] <= 0
                ):
                    return False, f"foc={foc} state={tag}: sync_bar={sb}, tile={sync_t}"
            elif sb["vis"] != 0:
                return False, f"foc={foc} state={tag}: expected sync_bar hidden, got {sb}"
            if want_pip:
                if (
                    sp["vis"] != 1
                    or sp["w"] != 4
                    or sp["h"] != 4
                    or (sp["x"] - sync_t["x"]) != (sync_t["w"] - 6)
                    or (sp["y"] - sync_t["y"]) != 2
                    or sp["col"] != want_pip_col
                    or sp["fb_px"] <= 0
                ):
                    return False, f"foc={foc} state={tag}: sync_pip={sp}, tile={sync_t}"
            elif sp["vis"] != 0:
                return False, f"foc={foc} state={tag}: expected sync_pip hidden, got {sp}"
    return True, "24px Sync tile uses PUA rune + verified sync_bar/sync_pip geometry, colors, and pixels across focus=5 and focus=2"


def t1_f14_04(w: Path) -> Tuple[bool, str]:
    p = ec.PROBES.get_ui_probe(1)
    cases = [
        ("fault", ["0", "0", "0", "3", "0", "0", "0", "0", "0", "0", "1"], 3, ec.UI_COL_RED, "Storage error"),
        ("dn",    ["1", "3", "5", "5", "2", "0", "2800000", "42", "0", "0", "1"], 5, ec.UI_COL_TEXT, "REC_0042"),
        ("up",    ["1", "3", "5", "5", "2", "1", "18000", "50", "0", "0", "1"], 5, ec.UI_COL_TEXT, "REC_0042"),
        ("tr",    ["1", "3", "5", "5", "3", "0", "0", "0", "2", "0", "1"], 5, ec.UI_COL_TEXT, "Transcribing"),
        ("conn",  ["1", "3", "5", "5", "1", "0", "0", "0", "0", "0", "1"], 5, ec.UI_COL_TEXT, "Connecting"),
        ("unsyn", ["1", "3", "5", "5", "0", "0", "0", "0", "0", "3", "1"], 5, ec.UI_COL_AMBER, "3 unsynced"),
        ("idle",  ["1", "3", "5", "5", "0", "0", "0", "0", "0", "0", "1"], 5, ec.UI_COL_DIM, "Zirmeto_1D"),
    ]
    for tag, args, idx, want_col, want_sub in cases:
        r = ec.run_json_cmd([str(p), "home"] + args)
        t = r["tiles"][idx]
        txt = t["d0"] + " " + t["d1"]
        col_ok = t["d1_col"] == want_col
        if want_sub.lower() not in txt.lower() or not col_ok:
            return False, f"{tag}: txt={txt!r} cols=({hex(t['d0_col'])},{hex(t['d1_col'])}) want_col={hex(want_col)}"
    return True, "All 7 Sync detail states & colors match REVIEW:B2"


def t1_f14_05(w: Path) -> Tuple[bool, str]:
    p = ec.PROBES.get_ui_probe(1)
    nosd = ec.run_json_cmd([str(p), "home", "0", "3", "5", "0"])
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    t0 = nosd["tiles"][0]
    ok = (
        nosd["vis_n"] == 4
        and t0["d0"] == "Resume"
        and "Storage error" in t0["d1"]
        and t0["d1_col"] == ec.UI_COL_RED
        and "Live Set 01" in m3.get("home_music", "")
        and "3 of 5" in m3.get("home_music", "")
    )
    return ok, f"nosd_n={nosd['vis_n']}, t0={(t0['d0'], t0['d1'], hex(t0['d1_col']))}, home_music={m3.get('home_music')!r}"


# =============================================================================
# Feature #15: Shared Grouped Library UI & i18n
# =============================================================================

def t1_f15_01(w: Path) -> Tuple[bool, str]:
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    ok = m3.get("grp_r0") == "AUSTEN" and "2 / 2" in m3.get("grp_sub", "") and m3.get("grp_r1_col") == ec.UI_COL_DIM
    return ok, f"m3={m3}"


def t1_f15_02(w: Path) -> Tuple[bool, str]:
    img = w / "f15_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Austen/Emma", "01.wav", wav)
    b.write_bytes("/audiobooks/Austen/Persuasion", "01.wav", wav)
    b.write_bytes("/audiobooks/Melville/Moby Dick", "01.wav", wav)
    b.write_bytes("/audiobooks/Stevenson/Jekyll Hyde", "01.wav", wav)
    b.write_bytes("/audiobooks/Stevenson/Treasure Island", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    # Persist lib[1] pointing to Stevenson/Jekyll Hyde
    ofl2 = ec.build_ofl2(
        1,
        [("", "", 0, 0, 0, 0, 0), ("/audiobooks/Stevenson/Jekyll Hyde", "01.wav", 10, 1, 1, 1, 0), ("", "", 0, 0, 0, 0, 0)],
    )
    b.write_bytes("/cassini", "last_loc.bin", ofl2)
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:author@2640"] + _press_seq("ENTER", 2700) + ["snap:books@2820"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=2850)
    root, s = sim["snaps"]
    ok = (root["sel"] == 2 and "Stevenson" in root["rows"][root["sel"]]["n"]
          and s["fc"] == 2 and s["sel"] == 0 and "Jekyll" in s["rows"][0]["n"] and "Treasure" in s["rows"][1]["n"])
    return ok, f"scroll={s['scroll']}, rows={s['rows']}"


def t1_f15_03(w: Path) -> Tuple[bool, str]:
    p = ec.PROBES.get_ui_probe(1)
    r = ec.run_json_cmd([str(p), "files_render", "0", "0"])
    bar_l_end = r["bar_l_x"] + min(r["bar_l_w"], r["bar_l_obj_w"])
    right_lim = min(r["clk_x"], r["hp_x"]) if r["hp_x"] > 0 else r["clk_x"]
    clk_hp_ok = (r["hp_x"] == 0) or ((r["clk_x"] + r["clk_tw"]) <= r["hp_x"]) or ((r["hp_x"] + r["hp_w"]) <= r["clk_x"])
    no_overlap = bar_l_end <= r["sub_x"] and (r["sub_x"] + r["sub_w"]) <= right_lim and clk_hp_ok
    ru_title = "\u0412\u043e\u0439\u043d\u0430 \u0438 \u043c\u0438\u0440 \u2014 \u041b\u0435\u0432 \u0422\u043e\u043b\u0441\u0442\u043e\u0439"
    r_ru = ec.run_json_cmd([str(p), "files_render", "17", "0", "135", "0", "0", ru_title])
    ru_bar_end = r_ru["bar_l_x"] + min(r_ru["bar_l_w"], r_ru["bar_l_obj_w"])
    ru_ok = (
        isinstance(r_ru["bar_l"], str)
        and "\ufffd" not in r_ru["bar_l"]
        and (r_ru["bar_l"].endswith("...") or "\u2026" in r_ru["bar_l"])
        and ru_bar_end <= r_ru["sub_x"]
    )
    ok = no_overlap and ("..." in r["bar_l"] or "\u2026" in r["bar_l"]) and ru_ok
    return ok, f"r={r}, r_ru={r_ru}"


def t1_f15_04(w: Path) -> Tuple[bool, str]:
    p = ec.PROBES.get_ui_probe(1)
    # EN=0, FR=2, DE=4, RU=17 (FR/RU exceed 152 px and trigger compact ▶ fallback; EN/DE fit <=152 px)
    for lang in (0, 2, 4, 17):
        r = ec.run_json_cmd([str(p), "files_render", str(lang), "0"])
        if r["foot_w"] > 154:
            return False, f"lang={lang}: foot={r['foot']!r}, foot_w={r['foot_w']}"
        if lang in (2, 17) and "\u25b6" not in r["foot"]:
            return False, f"lang={lang}: expected compact ▶ fallback, got {r['foot']!r}"
        if r["raw_foot_w"] > 152 and "\u25b6" not in r["foot"]:
            return False, f"lang={lang}: raw_foot_w={r['raw_foot_w']} > 152 without ▶: {r['foot']!r}"
    bnd = ec.run_json_cmd([str(p), "footer_boundary"])
    w152, w153 = bnd["w152"], bnd["w153"]
    if w152["raw_foot_w"] != 152 or "\u25b6" in w152["foot"] or w152["foot"] != w152["raw_foot"]:
        return False, f"boundary 152 failed: {w152}"
    if w153["raw_foot_w"] != 153 or "\u25b6" not in w153["foot"] or w153["foot_w"] > 154:
        return False, f"boundary 153 failed: {w153}"
    return True, f"All languages + exact 152/153 px boundary verified: {bnd}"


def t1_f15_05(w: Path) -> Tuple[bool, str]:
    r = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "i18n_audit"])
    ok = r.get("lang_count") == 18 and r.get("empty") == 0 and r.get("missing_sm") == 0 and r.get("missing_md") == 0
    return ok, f"audit={r}"


# =============================================================================
# Feature #16: Book / Music / Shuffle / .cwx Player Headers
# =============================================================================

def t1_f16_01(w: Path) -> Tuple[bool, str]:
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    # The probe's model has wired headphones in: their icon is in the player's status bar (the volume overlay
    # is temporary and no longer says it), and the book title next to it is shortened to end before the icon.
    # No pill at 1x, so the chapter title has the whole line; the footer at 1x offers the 10 s jumps.
    ok = (
        "3/10" in m3.get("pb_l", "")
        and "Jekyll" in m3.get("pb_l", "")
        and m3.get("pb_hp_hid") == 0
        and m3.get("pb_l2") == "Dr Jekyll Was Quite at Ease"
        and "10s" in m3.get("pb_foot", "") and "\u00d7" not in m3.get("pb_foot", "")
    )
    return ok, f"m3={m3}"


def t1_f16_02(w: Path) -> Tuple[bool, str]:
    img = w / "f16_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(4.0)
    for t in range(1, 6):
        b.write_bytes("/music/Test Artist/Live Set 01", f"{t:02d}_Track{t}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("RIGHT", 2700) + _press_seq("ENTER", 2900)
        + _press_seq("RIGHT", 3100) + _press_seq("RIGHT", 3300) + _press_seq("ENTER", 3500)
        + ["snap:play@3700"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3850)
    s = sim["snaps"][0]
    ok = s["scr"] == 4 and "3/5" in s["play_bar_l"] and "Live Set 01" in s["play_bar_l"] and "Prev" in s["player_footer"] and "Next" in s["player_footer"]
    return ok, f"scr={s['scr']}, play_bar_l={s['play_bar_l']!r}, foot={s['player_footer']!r}"


def t1_f16_03(w: Path) -> Tuple[bool, str]:
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    # (headphones in: the artist ends before their icon in the status bar, "Demo Art...")
    ok = "\ue005" in m3.get("shuf_l", "") and "Demo Art" in m3.get("shuf_l", "") and m3.get("shuf_l2") == "Track One" and "Prev" in m3.get("shuf_foot", "")
    return ok, f"m3={m3}"


def t1_f16_04(w: Path) -> Tuple[bool, str]:
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    ok = "3/10" in (m3.get("ptr_l", "") + " " + m3.get("ptr_sub", ""))
    return ok, f"ptr_l={m3.get('ptr_l')!r}, ptr_sub={m3.get('ptr_sub')!r}"


def t1_f16_05(w: Path) -> Tuple[bool, str]:
    # Check Book speed=4 (hold RIGHT into the dial at 2x, then one tap) and End state in fw_sim
    img = w / "f16_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/Book", "01.wav", ec.build_pcm_wav(2.0))
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600)
        + _press_seq("ENTER", 2700) + _press_seq("ENTER", 2900)
        + _press_seq("RIGHT", 3050, 420) + _press_seq("RIGHT", 3520)
        + ["snap:fast@3640", "snap:end@4500"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=4600)
    s_fast, s_end = sim["snaps"][0], sim["snaps"][1]
    ok = "Fast" in s_fast["play_bar_l"] and ("End" in s_end["play_bar_l"] or "Replay" in s_end["player_footer"])
    return ok, f"fast={s_fast['play_bar_l']!r}, end={s_end['play_bar_l']!r}/{s_end['player_footer']!r}"


# =============================================================================
# Feature #17: Player Keys (track_first) & .cwx Toggle
# =============================================================================

def t1_f17_01(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_player_m4_probe())])
    t150 = res["tap150"]
    ok = t150["press"] == 0 and t150["hold"] == 0 and t150["rel"] == res["ACT_TRACK_NEXT"]
    return ok, f"tap150={t150}"


def t1_f17_02(w: Path) -> Tuple[bool, str]:
    img = w / "f17_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(6.0)
    b.write_bytes("/music/Artist/Album", "01_First.wav", wav)
    b.write_bytes("/music/Artist/Album", "02_Second.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    # Play track 2, wait > 3.2s -> tap LEFT -> restarts 02_Second at 0:00 -> immediately tap LEFT (<3s) -> switches to 01_First
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("RIGHT", 2700) + _press_seq("ENTER", 2900)
        + _press_seq("RIGHT", 3100) + _press_seq("ENTER", 3300)
        + _press_seq("LEFT", 6600, 60) + ["snap:restart@6800"]
        + _press_seq("LEFT", 7000, 60) + ["snap:prev_trk@7200"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=7350)
    s_rst, s_prv = sim["snaps"][0], sim["snaps"][1]
    ok = s_rst["scr"] == 4 and s_prv["scr"] == 4 and "Second" in s_rst["player_date"] and s_rst["pos"] <= 1 and "First" in s_prv["player_date"]
    return ok, f"scrs=({s_rst['scr']},{s_prv['scr']}), restart={s_rst['player_date']}@{s_rst['pos']}, prev={s_prv['player_date']}"


def t1_f17_03(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_player_m4_probe())])
    b349 = res["b349"]
    b350x = res["b350_exact"]
    b350 = res["b350"]
    eb = res["edge_boundary"]
    ok = (
        b349["press"] == 0
        and b349["hold"] == 0
        and b349["rel"] == res["ACT_TRACK_NEXT"]
        and b349["rel_ms"] == 479
        and b349["act_479"] == res["ACT_TRACK_NEXT"]
        and b350x["hold_ms"] == 480
        and b350x["act_479"] == 0
        and b350x["act_480"] == res["ACT_SEEK_FWD"]
        and b350x["rel"] == res["ACT_SEEK_STOP"]
        and b350["press"] == 0
        and b350["hold"] == res["ACT_SEEK_FWD"]
        and b350["reps"] >= 2
        and b350["rep_times"] == [480, 980, 1480]
        and b350["rel"] == res["ACT_SEEK_STOP"]
        and b350["rel"] != res["ACT_TRACK_NEXT"]
        and eb["t479"] == 0
        and eb["r479"] == res["ACT_TRACK_NEXT"]
        and eb["t2_479"] == 0
        and eb["t2_480"] == res["ACT_SEEK_FWD"]
        and eb["t2_481"] == 0
        and eb["r2_481"] == res["ACT_SEEK_STOP"]
        and eb["prev_349"] == res["ACT_TRACK_PREV"]
        and eb["prev_350"] == res["ACT_SEEK_BACK"]
        and eb["prev_479"] == 0
        and eb["prev_480"] == res["ACT_SEEK_BACK"]
        and eb["prev_rel"] == res["ACT_SEEK_STOP"]
    )
    return ok, f"b349={b349}, b350x={b350x}, b350={b350}, eb={eb}"


def t1_f17_04(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_player_probe()), "speed_mode_keys"])
    # Jump mode: at 1x a tap is silent until its debounced release, which jumps 10 s; in the speed dial the
    # debounced press steps the dial and the release is silent.
    ok = (
        res["act_100"] == 0 and res["act_129"] == 0 and res["act_130"] == 0 and res["act_rel"] == 0
        and res["rel_229"] == 0 and res["rel_230"] == res["want_jump_fwd"]
        and res["dial_100"] == 0 and res["dial_129"] == 0 and res["dial_130"] == res["want_seek_fwd"]
        and res["dial_rel"] == 0
        and res["want_jump_fwd"] != res["want_seek_fwd"]
    )
    return ok, f"res={res}"


def t1_f17_05(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_player_m4_probe())])
    ok499 = res["ok_cwx_499"]
    ok500 = res["ok_cwx_500"]
    nocwx = res["ok_nocwx_500"]
    ok = (
        ok499["held_hide"] == 0
        and ok499["held_pstate"] == 0
        and ok499["hide"] == 0
        and ok499["pstate"] == 1
        and ok500["h699"] == 0
        and ok500["p699"] == 0
        and ok500["h701"] == 1
        and ok500["p701"] == 0
        and ok500["hide_1"] == 1
        and ok500["pstate_1"] == 0
        and ok500["h1399"] == 1
        and ok500["p1399"] == 0
        and ok500["h1401"] == 0
        and ok500["p1401"] == 0
        and ok500["hide_2"] == 0
        and ok500["pstate_2"] == 0
        and nocwx["hide"] == 0
    )
    return ok, f"ok499={ok499}, ok500={ok500}, nocwx={nocwx}"


# =============================================================================
# Feature #18: sdcard/ Skeleton & README.html
# =============================================================================

def t1_f18_01(w: Path) -> Tuple[bool, str]:
    sd_dir = ec.REPO_ROOT / "sdcard"
    expected = [
        sd_dir / "README.html",
        sd_dir / "record" / "README.html",
        sd_dir / "record-ns" / "README.html",
        sd_dir / "audiobooks" / "README.html",
        sd_dir / "music" / "README.html",
        sd_dir / "cassini" / "README.html",
    ]
    missing = [str(p) for p in expected if not p.is_file()]
    wavs = [str(p) for p in sd_dir.rglob("*") if p.is_file() and p.suffix.lower() == ".wav"] if sd_dir.exists() else []
    ok = len(missing) == 0 and len(wavs) == 0
    return ok, f"missing={missing}, wavs={wavs}"


def t1_f18_02(w: Path) -> Tuple[bool, str]:
    sd_dir = ec.REPO_ROOT / "sdcard"
    checks = {
        sd_dir / "README.html": ["record", "audiobooks", "music", "cassini"],
        sd_dir / "record" / "README.html": ["record", "cwx"],
        sd_dir / "record-ns" / "README.html": ["record-ns"],
        sd_dir / "audiobooks" / "README.html": ["audiobooks", "2 levels", "stevenson", "other"],
        sd_dir / "music" / "README.html": ["music", "2 levels", "/music/artist/2026 - album/", "/art/artist/2026 - album/cover.rgb", "other"],
        sd_dir / "cassini" / "README.html": ["settings.bin", "last_loc.bin"],
    }
    for path, kws in checks.items():
        if not path.is_file():
            return False, f"missing {path}"
        txt = path.read_text(encoding="utf-8", errors="replace").lower()
        if "<!doctype html" not in txt or "<html" not in txt or "</html>" not in txt:
            return False, f"malformed HTML in {path}"
        for kw in kws:
            if kw not in txt:
                return False, f"{path} missing keyword {kw!r}"
    return True, "All 6 README.html files well-formed and document exact directory roles"


def t1_f18_03(w: Path) -> Tuple[bool, str]:
    mk = (ec.OPEN_FW_DIR / "Makefile").read_text(encoding="utf-8")
    in_mk = "sdcard/" in mk or "README.html" in mk
    fw_sim_bin = ec.PROBES.get_fw_sim(bt=False)
    sim_bytes = fw_sim_bin.read_bytes()
    sim_has_html = b"README.html" in sim_bytes or b"<!DOCTYPE html" in sim_bytes
    src_hits: List[str] = []
    for sub in ("src", "include"):
        base = ec.OPEN_FW_DIR / sub
        if base.exists():
            for p in base.rglob("*"):
                if p.is_file() and p.suffix in (".c", ".h"):
                    txt = p.read_text(encoding="utf-8", errors="replace")
                    if "README.html" in txt or "<!DOCTYPE html" in txt:
                        src_hits.append(str(p.relative_to(ec.OPEN_FW_DIR)))
    return (not in_mk) and (not sim_has_html) and (len(src_hits) == 0), (
        f"in_mk={in_mk}, sim_has_html={sim_has_html}, src_hits={src_hits}"
    )


def t1_f18_04(w: Path) -> Tuple[bool, str]:
    img = w / "f18_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    sd_dir = ec.REPO_ROOT / "sdcard"
    for d in ("record", "record-ns", "audiobooks", "music", "cassini"):
        b.mkdir(f"/{d}")
    for html in sd_dir.rglob("README.html"):
        rel_dir = "/" + str(html.parent.relative_to(sd_dir)).replace(".", "")
        if rel_dir == "/":
            rel_dir = "/"
        b.write_bytes(rel_dir, "README.html", html.read_bytes())
    sim = ec.run_fw_sim(img, events=["snap:home@2300"], end_ms=2450)
    snap = sim["snaps"][0]
    ok = sim["rec_count"] == 0 and sim["books_count"] == 0 and sim["music_count"] == 0 and snap["vis_n"] == 4
    return ok, f"counts=({sim['rec_count']},{sim['books_count']},{sim['music_count']}), vis_n={snap['vis_n']}"


def t1_f18_05(w: Path) -> Tuple[bool, str]:
    prov = ec.REPO_ROOT / "tools" / "sd_provision.py"
    if not prov.is_file():
        return False, f"missing {prov}"
    img = w / "f18_05.img"
    ec.create_blank_exfat(img, size_mb=8)
    res = subprocess.run(
        ["python3", str(prov), "--image", str(img)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0,
    )
    rc_f, _out_f, err_f = ec.fsck_exfat(img)
    if res.returncode != 0 or rc_f != 0:
        return False, f"prov_rc={res.returncode}, fsck_rc={rc_f} {err_f}"
    exfat_probe = ec.PROBES.get_exfat_probe()
    sd_dir = ec.REPO_ROOT / "sdcard"
    targets = [
        ("/README.html", sd_dir / "README.html"),
        ("/record/README.html", sd_dir / "record" / "README.html"),
        ("/record-ns/README.html", sd_dir / "record-ns" / "README.html"),
        ("/audiobooks/README.html", sd_dir / "audiobooks" / "README.html"),
        ("/music/README.html", sd_dir / "music" / "README.html"),
        ("/cassini/README.html", sd_dir / "cassini" / "README.html"),
    ]
    for i, (sd_p, host_p) in enumerate(targets):
        out_p = w / f"readme_{i}.html"
        rr = ec.run_json_cmd([str(exfat_probe), "read", str(img), sd_p, str(out_p)])
        if rr.get("rc") != 0 or not out_p.exists() or out_p.read_bytes() != host_p.read_bytes():
            return False, f"mismatch on {sd_p}: rr={rr}"
    return True, "sd_provision --image passed fsck.exfat and all 6 README.html matched byte-for-byte"


# =============================================================================
# Feature #19: tools/media_to_device.py & Provisioning
# =============================================================================

def _require_media_tool() -> Path:
    p = ec.REPO_ROOT / "tools" / "media_to_device.py"
    if not p.is_file():
        raise FileNotFoundError(f"missing {p}")
    return p


def t1_f19_01(w: Path) -> Tuple[bool, str]:
    tool = _require_media_tool()
    src_dir = w / "src_book"
    src_dir.mkdir(parents=True, exist_ok=True)
    wav_in = ec.build_pcm_wav(2.0, sample_rate=22050, channels=2)
    for i in range(1, 4):
        (src_dir / f"{i:02d}_Chapter_{i}.wav").write_bytes(wav_in)
    dest = w / "sd_book"
    res = subprocess.run(
        ["python3", str(tool), str(src_dir), "--dest", str(dest), "--type", "books", "--author", "Test Author", "--book", "Test Book"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0,
    )
    if res.returncode != 0:
        return False, f"media_to_device failed: {res.stderr}"
    wavs = sorted((dest / "audiobooks" / "Test Author" / "Test Book").glob("*.wav"))
    if len(wavs) != 3:
        return False, f"expected 3 wavs, got {wavs}"
    info = ec.run_json_cmd([str(ec.PROBES.get_player_probe()), "parse_wav", str(wavs[0])])
    ok = info["rc"] == 0 and info["fmt"] == 0x11 and info["ch"] == 1 and info["rate"] == 16000
    return ok, f"wav={wavs[0].name}, info={info}"


def t1_f19_02(w: Path) -> Tuple[bool, str]:
    tool = _require_media_tool()
    src_dir = w / "src_music"
    src_dir.mkdir(parents=True, exist_ok=True)
    # Build tagged mp3 via ffmpeg
    raw_wav = w / "tone.wav"
    raw_wav.write_bytes(ec.build_pcm_wav(2.0, sample_rate=44100, channels=2))
    mp3 = src_dir / "01_Opening.mp3"
    subprocess.run(
        [
            "ffmpeg", "-y", "-v", "error", "-i", str(raw_wav),
            "-metadata", "artist=Test Artist", "-metadata", "album=Live Set 01",
            "-metadata", "title=Opening Track", "-metadata", "track=1/5",
            str(mp3),
        ],
        check=True,
        timeout=60.0,
    )
    dest = w / "sd_music"
    res = subprocess.run(
        ["python3", str(tool), str(src_dir), "--dest", str(dest), "--type", "music"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0,
    )
    if res.returncode != 0:
        return False, f"media_to_device failed: {res.stderr}"
    wavs = sorted((dest / "music").rglob("*.wav"))
    if not wavs:
        return False, f"no output wavs under {dest / 'music'}"
    info = ec.run_json_cmd([str(ec.PROBES.get_player_probe()), "parse_wav", str(wavs[0])])
    ok = info["rc"] == 0 and info["fmt"] == 0x11 and info["ch"] == 2 and info["rate"] in (22050, 32000)
    return ok, f"wav={wavs[0]}, info={info}"


def t1_f19_03(w: Path) -> Tuple[bool, str]:
    tool = _require_media_tool()
    src_dir = w / "src_cwx"
    src_dir.mkdir(parents=True, exist_ok=True)
    (src_dir / "01_Chap.wav").write_bytes(ec.build_pcm_wav(3.0))
    (src_dir / "01_Chap.srt").write_text(
        "1\n00:00:00,100 --> 00:00:01,500\nHello world from Cassini\n\n"
        "2\n00:00:01,600 --> 00:00:02,800\nSecond caption line\n",
        encoding="utf-8",
    )
    dest = w / "sd_cwx"
    res = subprocess.run(
        ["python3", str(tool), str(src_dir), "--dest", str(dest), "--type", "books", "--author", "A", "--book", "B"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0,
    )
    if res.returncode != 0:
        return False, f"media_to_device failed: {res.stderr}"
    cwxs = list((dest / "audiobooks").rglob("*.cwx"))
    if not cwxs:
        return False, "no .cwx generated"
    info = ec.run_json_cmd([str(ec.PROBES.get_player_probe()), "parse_cwx", str(cwxs[0])])
    ok = info["rc_open"] == 0 and info["rc_seek"] == 0 and info["word_count"] >= 5 and info["monotonic"] == 1
    return ok, f"cwx={cwxs[0].name}, info={info}"


def t1_f19_04(w: Path) -> Tuple[bool, str]:
    prov = ec.REPO_ROOT / "tools" / "sd_provision.py"
    if not prov.is_file():
        return False, f"missing {prov}"
    missing_mnt = w / "sd_mnt_missing"
    miss_res = subprocess.run(
        ["python3", str(prov), "--mount", str(missing_mnt)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0,
    )
    if miss_res.returncode == 0 or missing_mnt.exists():
        return False, f"expected --mount on missing dir to fail cleanly: rc={miss_res.returncode}, exists={missing_mnt.exists()}"
    mount_dir = w / "sd_mnt"
    mount_dir.mkdir(parents=True, exist_ok=True)
    res = subprocess.run(
        ["python3", str(prov), "--mount", str(mount_dir)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0,
    )
    dirs_ok = all((mount_dir / d).is_dir() for d in ("record", "record-ns", "audiobooks", "music", "cassini"))
    htmls_ok = (mount_dir / "README.html").is_file() and all((mount_dir / d / "README.html").is_file() for d in ("record", "record-ns", "audiobooks", "music", "cassini"))
    return res.returncode == 0 and dirs_ok and htmls_ok, f"rc={res.returncode}, dirs={dirs_ok}, htmls={htmls_ok}"


def t1_f19_05(w: Path) -> Tuple[bool, str]:
    res = subprocess.run(
        ["python3", str(ec.REPO_ROOT / "tools" / "test_tools.py")],
        cwd=str(ec.REPO_ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=120.0,
    )
    ok = res.returncode == 0
    tail = (res.stdout + res.stderr).strip().splitlines()[-3:]
    return ok, f"rc={res.returncode}, tail={tail}"


# =============================================================================
# Registry of all 95 Tier-1 Test Cases
# =============================================================================

TIER1_CASES: List[Tuple[str, str, Callable[[Path], Tuple[bool, str]]]] = [
    ("T1-F01-01", "F01", t1_f01_01), ("T1-F01-02", "F01", t1_f01_02), ("T1-F01-03", "F01", t1_f01_03), ("T1-F01-04", "F01", t1_f01_04), ("T1-F01-05", "F01", t1_f01_05),
    ("T1-F02-01", "F02", t1_f02_01), ("T1-F02-02", "F02", t1_f02_02), ("T1-F02-03", "F02", t1_f02_03), ("T1-F02-04", "F02", t1_f02_04), ("T1-F02-05", "F02", t1_f02_05),
    ("T1-F03-01", "F03", t1_f03_01), ("T1-F03-02", "F03", t1_f03_02), ("T1-F03-03", "F03", t1_f03_03), ("T1-F03-04", "F03", t1_f03_04), ("T1-F03-05", "F03", t1_f03_05),
    ("T1-F04-01", "F04", t1_f04_01), ("T1-F04-02", "F04", t1_f04_02), ("T1-F04-03", "F04", t1_f04_03), ("T1-F04-04", "F04", t1_f04_04), ("T1-F04-05", "F04", t1_f04_05),
    ("T1-F05-01", "F05", t1_f05_01), ("T1-F05-02", "F05", t1_f05_02), ("T1-F05-03", "F05", t1_f05_03), ("T1-F05-04", "F05", t1_f05_04), ("T1-F05-05", "F05", t1_f05_05),
    ("T1-F06-01", "F06", t1_f06_01), ("T1-F06-02", "F06", t1_f06_02), ("T1-F06-03", "F06", t1_f06_03), ("T1-F06-04", "F06", t1_f06_04), ("T1-F06-05", "F06", t1_f06_05),
    ("T1-F07-01", "F07", t1_f07_01), ("T1-F07-02", "F07", t1_f07_02), ("T1-F07-03", "F07", t1_f07_03), ("T1-F07-04", "F07", t1_f07_04), ("T1-F07-05", "F07", t1_f07_05),
    ("T1-F08-01", "F08", t1_f08_01), ("T1-F08-02", "F08", t1_f08_02), ("T1-F08-03", "F08", t1_f08_03), ("T1-F08-04", "F08", t1_f08_04), ("T1-F08-05", "F08", t1_f08_05),
    ("T1-F09-01", "F09", t1_f09_01), ("T1-F09-02", "F09", t1_f09_02), ("T1-F09-03", "F09", t1_f09_03), ("T1-F09-04", "F09", t1_f09_04), ("T1-F09-05", "F09", t1_f09_05),
    ("T1-F10-01", "F10", t1_f10_01), ("T1-F10-02", "F10", t1_f10_02), ("T1-F10-03", "F10", t1_f10_03), ("T1-F10-04", "F10", t1_f10_04), ("T1-F10-05", "F10", t1_f10_05),
    ("T1-F11-01", "F11", t1_f11_01), ("T1-F11-02", "F11", t1_f11_02), ("T1-F11-03", "F11", t1_f11_03), ("T1-F11-04", "F11", t1_f11_04), ("T1-F11-05", "F11", t1_f11_05),
    ("T1-F12-01", "F12", t1_f12_01), ("T1-F12-02", "F12", t1_f12_02), ("T1-F12-03", "F12", t1_f12_03), ("T1-F12-04", "F12", t1_f12_04), ("T1-F12-05", "F12", t1_f12_05),
    ("T1-F13-01", "F13", t1_f13_01), ("T1-F13-02", "F13", t1_f13_02), ("T1-F13-03", "F13", t1_f13_03), ("T1-F13-04", "F13", t1_f13_04), ("T1-F13-05", "F13", t1_f13_05),
    ("T1-F14-01", "F14", t1_f14_01), ("T1-F14-02", "F14", t1_f14_02), ("T1-F14-03", "F14", t1_f14_03), ("T1-F14-04", "F14", t1_f14_04), ("T1-F14-05", "F14", t1_f14_05),
    ("T1-F15-01", "F15", t1_f15_01), ("T1-F15-02", "F15", t1_f15_02), ("T1-F15-03", "F15", t1_f15_03), ("T1-F15-04", "F15", t1_f15_04), ("T1-F15-05", "F15", t1_f15_05),
    ("T1-F16-01", "F16", t1_f16_01), ("T1-F16-02", "F16", t1_f16_02), ("T1-F16-03", "F16", t1_f16_03), ("T1-F16-04", "F16", t1_f16_04), ("T1-F16-05", "F16", t1_f16_05),
    ("T1-F17-01", "F17", t1_f17_01), ("T1-F17-02", "F17", t1_f17_02), ("T1-F17-03", "F17", t1_f17_03), ("T1-F17-04", "F17", t1_f17_04), ("T1-F17-05", "F17", t1_f17_05),
    ("T1-F18-01", "F18", t1_f18_01), ("T1-F18-02", "F18", t1_f18_02), ("T1-F18-03", "F18", t1_f18_03), ("T1-F18-04", "F18", t1_f18_04), ("T1-F18-05", "F18", t1_f18_05),
    ("T1-F19-01", "F19", t1_f19_01), ("T1-F19-02", "F19", t1_f19_02), ("T1-F19-03", "F19", t1_f19_03), ("T1-F19-04", "F19", t1_f19_04), ("T1-F19-05", "F19", t1_f19_05),
]
