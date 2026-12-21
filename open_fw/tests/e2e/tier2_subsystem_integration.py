#!/usr/bin/env python3
"""
Tier 2 — Subsystem Boundary, Corner-Case & Error-Handling Tests (95 cases: T2-F01-01 .. T2-F19-05).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

from functools import cmp_to_key
from pathlib import Path
import re
import shutil
import struct
import subprocess
from typing import Any, Callable, List, Tuple

import e2e_common as ec


def _dos_ts(year: int, month: int, day: int, hour: int = 12, minute: int = 0, sec: int = 0) -> int:
    return (((year - 1980) << 9) | (month << 5) | day) << 16 | ((hour << 11) | (minute << 5) | (sec // 2))


def _press_seq(key: str, start_ms: int, dur_ms: int = 60) -> List[str]:
    return [f"key:{key}@{start_ms}", f"key:NONE@{start_ms + dur_ms}"]


def _hold_seq(key: str, start_ms: int, dur_ms: int) -> List[str]:
    return [f"key:{key}@{start_ms}", f"key:NONE@{start_ms + dur_ms}"]


# =============================================================================
# Feature #1 Boundaries
# =============================================================================

def t2_f01_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f01_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    name_64b = ("a" * 60) + "äö"  # 60 + 2 + 2 = 64 UTF-8 bytes
    b.write_bytes("/record", name_64b, ec.build_pcm_wav(1.0))
    p_san = ec.PROBES.get_exfat_probe(san=True)
    items = ec.run_json_cmd([str(p_san), "list", str(img), "/record"])
    got = items[0]["name"] if items else ""
    raw = got.encode("utf-8")
    ok = len(raw) <= 63 and got == ("a" * 60 + "ä")
    return ok, f"len={len(raw)}, got={got!r}"


def t2_f01_02(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f01_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    name_64b = ("b" * 61) + "€"  # 61 + 3 = 64 UTF-8 bytes
    b.write_bytes("/record", name_64b, ec.build_pcm_wav(1.0))
    p_san = ec.PROBES.get_exfat_probe(san=True)
    items = ec.run_json_cmd([str(p_san), "list", str(img), "/record"])
    got = items[0]["name"] if items else ""
    raw = got.encode("utf-8")
    ok = len(raw) <= 63 and got == ("b" * 61)
    return ok, f"len={len(raw)}, got={got!r}"


def t2_f01_03(w: Path) -> Tuple[bool, str]:
    p_san = ec.PROBES.get_exfat_probe(san=True)
    cases = [
        ("nul_surr", [ord("a"), 0xD800, ord("b"), 0x0000, ord("z")], 5, "a_b", False),
        ("fff_surr", [ord("a"), 0xD800, ord("b"), 0xFFFF, 0x0000, ord("z")], 6, "a_b\uffff", False),
        ("bmp_ffff", [ord("a"), 0xFFFF, ord("b")], 3, "a\uffffb", True),
    ]
    results = []
    for tag, units, name_len, want, expect_find in cases:
        img = w / f"t2_f01_03_{tag}.img"
        b = ec.ExfatImageBuilder(img, size_mb=8)
        b.write_bytes("/record", f"ab_{tag}.wav", ec.build_pcm_wav(1.0))
        raw = bytearray(img.read_bytes())
        idx = raw.find(b"a\x00b\x00_\x00")
        if idx < 0:
            return False, f"{tag}: placeholder entry not found"
        c1_off = idx - 2
        c0_off = c1_off - 32
        e85_off = c0_off - 32
        if raw[e85_off] != 0x85 or raw[c0_off] != 0xC0 or raw[c1_off] != 0xC1:
            return False, f"{tag}: unexpected dir entry layout"
        raw[c0_off + 3] = name_len
        nh = ec._exfat_name_hash(units[:name_len], b._upcase_table)
        struct.pack_into("<H", raw, c0_off + 4, nh)
        for k in range(15):
            u = units[k] if k < len(units) else 0
            struct.pack_into("<H", raw, c1_off + 2 + k * 2, u)
        cs = ec._exfat_set_checksum(bytes(raw[e85_off : e85_off + 96]))
        struct.pack_into("<H", raw, e85_off + 2, cs)
        img.write_bytes(bytes(raw))

        items = ec.run_json_cmd([str(p_san), "list", str(img), "/record"])
        got = items[0]["name"] if items else ""
        if got != want or len(got.encode("utf-8")) > 63:
            return False, f"{tag}: got={got!r}, want={want!r}"
        found = ec.run_json_cmd([str(p_san), "find", str(img), f"/record/{want}"])
        if expect_find:
            if found.get("rc") != 0:
                return False, f"{tag}: find failed with NameHash={hex(nh)}: {found}"
        else:
            if found.get("rc") == 0:
                return False, f"{tag}: expected lossy entry find rejection, got {found}"
        results.append((tag, got, hex(nh), found.get("rc")))
    return True, f"cases={results}"


def t2_f01_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f01_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Čapek", "ä.wav", ec.build_pcm_wav(1.0))
    p = ec.PROBES.get_exfat_probe()
    f_prefix = ec.run_json_cmd([str(p), "find", str(img), "/audiobooks/Čapek2"])
    f_exact = ec.run_json_cmd([str(p), "find", str(img), "/audiobooks/Čapek/ä.wav"])
    f_umlaut_case = ec.run_json_cmd([str(p), "find", str(img), "/audiobooks/Čapek/Ä.wav"])
    f_ascii_ext = ec.run_json_cmd([str(p), "find", str(img), "/audiobooks/Čapek/ä.WAV"])
    ok = (
        f_prefix.get("rc") != 0
        and f_exact.get("rc") == 0
        and f_umlaut_case.get("rc") != 0
        and f_ascii_ext.get("rc") == 0
    )
    return ok, f"prefix={f_prefix}, uml={f_umlaut_case}, ascii_ext={f_ascii_ext}"


def t2_f01_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f01_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    long_name = ("LongTitle_" * 12) + "0123456789"  # 130 chars (9 x 0xC1 entries)
    b.write_bytes("/record", long_name, ec.build_pcm_wav(1.0))
    p_san = ec.PROBES.get_exfat_probe(san=True)
    items = ec.run_json_cmd([str(p_san), "list", str(img), "/record"])
    got = items[0]["name"] if items else ""
    ok = len(got.encode("utf-8")) == 63 and got == long_name[:63]
    return ok, f"len={len(got)}, got={got!r}"


# =============================================================================
# Feature #2 Boundaries
# =============================================================================

def t2_f02_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f02_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/CASSINI", "hidden.wav", ec.build_pcm_wav(1.0))
    xr = ec.run_json_cmd([str(ec.PROBES.get_xrec_probe()), "ls_and_put", str(img)])
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300) + ["snap:f@2550"], end_ms=2650)
    ok = sim["rec_count"] == 0 and sim["snaps"][0]["fc"] == 0 and "hidden.wav" not in xr.get("ls", "")
    return ok, f"rec={sim['rec_count']}, ls={xr.get('ls')!r}"


def t2_f02_02(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f02_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/cassini_extra", "a.wav", wav)
    b.write_bytes("/cassini2", "b.wav", wav)
    b.write_bytes("/cassini", "c.wav", wav)
    sim = ec.run_fw_sim(img, end_ms=2500)
    ok = sim["rec_count"] == 0 and sim["books_count"] == 0 and sim["music_count"] == 0
    return ok, f"counts=({sim['rec_count']},{sim['books_count']},{sim['music_count']})"


def t2_f02_03(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f02_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/cassini", "settings.bin", b"\xAA" * 32)
    b.write_bytes("/cassini", "last_loc.bin", ec.build_ofl2(0, [("", "", 0, 0, 0, 0, 0)] * 3, bad_crc=True))
    p = ec.PROBES.get_persist_probe(san=True)
    r_set = ec.run_json_cmd([str(p), "load_settings", str(img)])
    r_loc = ec.run_json_cmd([str(p), "load_v2", str(img)])
    sim = ec.run_fw_sim(img, end_ms=2500)
    ok = r_set.get("rc") == -1 and r_loc.get("rc_load") == -1 and sim["sd_ok"] == 1
    return ok, f"r_set={r_set}, r_loc={r_loc}"


def t2_f02_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f02_04.img"
    ec.ExfatImageBuilder(img, size_mb=8)  # fresh card with NO /cassini
    res = ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "roundtrip_v2", str(img)])
    rc_f, _, err_f = ec.fsck_exfat(img)
    ok = res.get("rc_save") == 0 and res.get("rc_load") == 0 and rc_f == 0
    return ok, f"res={res}, fsck={rc_f} {err_f}"


def t2_f02_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f02_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.mkdir("/record")
    ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "save_settings_and_loc", str(img)])
    res = ec.run_json_cmd([str(ec.PROBES.get_xrec_probe()), "put_cas_and_del", str(img)])
    fnd = ec.run_json_cmd([str(ec.PROBES.get_exfat_probe()), "find", str(img), "/cassini/settings.bin"])
    ok = "+XREC:ERR" in res.get("del_set", "") and "+XREC:ERR" in res.get("del_trav", "") and fnd.get("rc") == 0 and fnd.get("size") == 64
    return ok, f"del_set={res.get('del_set')!r}, del_trav={res.get('del_trav')!r}, settings={fnd}"


# =============================================================================
# Feature #3 Boundaries
# =============================================================================

def t2_f03_01(w: Path) -> Tuple[bool, str]:
    pol = ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "policy"])
    ok = pol["s12_3"] == 3 and pol["s12_10"] == 10 and pol["s12_11"] == ec.APMEM_POS_DONE and pol["s12_12"] == ec.APMEM_POS_DONE
    return ok, f"pol={pol}"


def t2_f03_02(w: Path) -> Tuple[bool, str]:
    pol = ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "policy"])
    ok = pol["s0_0"] == 0 and pol["s0_1"] == ec.APMEM_POS_DONE and pol["r0_5"] == 0
    return ok, f"pol={pol}"


def t2_f03_03(w: Path) -> Tuple[bool, str]:
    pol = ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "policy"])
    ok = pol["s5_4"] == 4 and pol["s5_5"] == ec.APMEM_POS_DONE
    return ok, f"pol={pol}"


def t2_f03_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f03_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/A/B", "01.wav", ec.build_pcm_wav(2.0))
    p = ec.PROBES.get_apmem_probe()
    pol = ec.run_json_cmd([str(p), "policy"])
    sl = ec.run_json_cmd([str(p), "save_load_pos", str(img), "/audiobooks/A/B", "01.wav", "500", str(0xFFFFFFFE)])
    ok = pol["r_done"] == 0 and sl["rc_load"] == 0 and sl["pos"] == 0xFFFFFFFE
    return ok, f"r_done={pol['r_done']}, sl={sl}"


def t2_f03_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f03_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/A/B", "ch1.wav", ec.build_pcm_wav(2.0))
    p = ec.PROBES.get_apmem_probe()
    ec.run_json_cmd([str(p), "save_load_pos", str(img), "/audiobooks/A/B", "ch1.wav", "1000", str(ec.APMEM_POS_DONE)])
    res = ec.run_json_cmd([str(p), "load_pos", str(img), "/audiobooks/A/B", "ch1.wav", "2000"])
    ok = res.get("rc_load") == -1
    return ok, f"res={res}"


# =============================================================================
# Feature #4 Boundaries
# =============================================================================

def t2_f04_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f04_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/BookA", "01.wav", ec.build_pcm_wav(1.0))
    b.write_bytes("/audiobooks/Author/BookA", ".autoplay.state", b"\x00" * 16384)
    res = ec.run_json_cmd([str(ec.PROBES.get_apmem_probe(san=True)), "load_summary", str(img), "/audiobooks/Author/BookA"])
    sim = ec.run_fw_sim(img, events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + ["snap:root@2700"], end_ms=2800)
    ok = res.get("rc_load") == -1 and sim["books_count"] == 1 and sim["snaps"][0]["scr"] == 3 and "finished" not in sim["snaps"][0]["footer"].lower()
    return ok, f"res={res}, scr={sim['snaps'][0]['scr']}, footer={sim['snaps'][0]['footer']!r}"


def t2_f04_02(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f04_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Tolstoy/War", "001.wav", ec.build_pcm_wav(1.0))
    res = ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "save_summary", str(img), "/audiobooks/Tolstoy/War", "135", "134", "135"])
    ok = res.get("rc_load") == 0 and res.get("got") == [135, 134, 135]
    return ok, f"res={res}"


def t2_f04_03(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "sec0"])
    ok = res.get("focus_match") == 1 and res.get("focus_nul") == 0 and res.get("got2") == [135, 134, 135]
    return ok, f"res={res}"


def t2_f04_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f04_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/BookZ", "01.wav", ec.build_pcm_wav(1.0))
    ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "save_summary", str(img), "/audiobooks/Author/BookZ", "0", "0", "0"])
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + ["snap:root@2700"], end_ms=2800)
    ft = sim["snaps"][0]["footer"].lower()
    ok = sim["snaps"][0]["scr"] == 3 and "finished" not in ft
    return ok, f"scr={sim['snaps'][0]['scr']}, footer={ft!r}"


def t2_f04_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f04_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/A/B", "01.wav", ec.build_pcm_wav(1.0))
    b.write_bytes("/audiobooks/A/B", ".autoplay.state", b"\xFF" * 512)
    p = ec.PROBES.get_apmem_probe(san=True)
    r_bad = ec.run_json_cmd([str(p), "load_summary", str(img), "/audiobooks/A/B"])
    r_fix = ec.run_json_cmd([str(p), "save_summary", str(img), "/audiobooks/A/B", "5", "1", "2"])
    fnd = ec.run_json_cmd([str(ec.PROBES.get_exfat_probe()), "find", str(img), "/audiobooks/A/B/.autoplay.state"])
    ok = r_bad.get("rc_load") == -1 and r_fix.get("rc_save") == 0 and r_fix.get("got") == [5, 1, 2] and fnd.get("size") == 16384
    return ok, f"bad={r_bad}, fix={r_fix}, fnd={fnd}"


# =============================================================================
# Feature #5 Boundaries
# =============================================================================

def t2_f05_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f05_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    ofl2 = ec.build_ofl2(1, [("/record", "a.wav", 1, 1, 1, 1, 0), ("/audiobooks/A/B", "01.wav", 2, 1, 2, 1, 0), ("/music/X/Y", "01.wav", 0, 1, 3, 1, 1)], bad_crc=True)
    b.write_bytes("/cassini", "last_loc.bin", ofl2)
    res = ec.run_json_cmd([str(ec.PROBES.get_persist_probe(san=True)), "load_v2", str(img)])
    ok = res.get("rc_load") == -1
    return ok, f"res={res}"


def t2_f05_02(w: Path) -> Tuple[bool, str]:
    p = ec.PROBES.get_persist_probe(san=True)
    # Wrong version=3, size=721, size=719
    for tag, blob in [
        ("ver3", ec.build_ofl2(0, [("", "", 0, 0, 0, 0, 0)] * 3, version=3)),
        ("sz721", ec.build_ofl2(0, [("", "", 0, 0, 0, 0, 0)] * 3) + b"\x00"),
        ("sz719", ec.build_ofl2(0, [("", "", 0, 0, 0, 0, 0)] * 3)[:719]),
    ]:
        img = w / f"t2_f05_02_{tag}.img"
        b = ec.ExfatImageBuilder(img, size_mb=8)
        b.write_bytes("/cassini", "last_loc.bin", blob)
        res = ec.run_json_cmd([str(p), "load_v2", str(img)])
        if res.get("rc_load") != -1:
            return False, f"{tag} unexpectedly accepted: {res}"
    return True, "All invalid version/size OFL2 payloads rejected (-1)"


def t2_f05_03(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f05_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    ofl2 = ec.build_ofl2(99, [("/record", "a.wav", 10, 1, 1, 0, 0), ("", "", 0, 0, 0, 0, 0), ("", "", 0, 0, 0, 0, 0)])
    b.write_bytes("/cassini", "last_loc.bin", ofl2)
    res = ec.run_json_cmd([str(ec.PROBES.get_persist_probe(san=True)), "load_v2", str(img)])
    ok = res.get("rc_load") == 0 and res.get("active_lib", 99) < 3 and res.get("has_last") == 0
    return ok, f"res={res}"


def t2_f05_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f05_04.img"
    ec.ExfatImageBuilder(img, size_mb=8)
    res = ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "dir_cap_test", str(img)])
    ok = res.get("rc_save") == 0 and res.get("rc_load") == 0 and res.get("len") == 159 and res.get("nul") == 0
    return ok, f"res={res}"


def t2_f05_05(w: Path) -> Tuple[bool, str]:
    p = ec.PROBES.get_persist_probe(san=True)
    img1 = w / "t2_f05_05a.img"
    b1 = ec.ExfatImageBuilder(img1, size_mb=8)
    b1.write_bytes("/cassini", "last_loc.bin", ec.build_ofl1(1, 50, "a.wav", "/record", bad_crc=True))
    r1 = ec.run_json_cmd([str(p), "load_v2", str(img1)])

    img2 = w / "t2_f05_05b.img"
    b2 = ec.ExfatImageBuilder(img2, size_mb=8)
    b2.write_bytes("/cassini", "last_loc.bin", ec.build_ofl1(1, 50, "", "/record", bad_crc=False))
    r2 = ec.run_json_cmd([str(p), "load_v2", str(img2)])
    ok = r1.get("rc_load") == -1 and r2.get("rc_load") == 0 and r2.get("has_last") == 0
    return ok, f"r1={r1}, r2={r2}"


# =============================================================================
# Feature #6 Boundaries
# =============================================================================

def t2_f06_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f06_01.img"
    out_img = w / "t2_f06_01_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav = ec.build_pcm_wav(1.0)
    for i in range(1, 162):
        b.write_bytes("/audiobooks/Author/MaxBook", f"{i:03d}.wav", wav)
    ap = ec.PROBES.get_apmem_probe()

    # 1. Fresh 161-chapter book (no pre-seeded summary): finishing ch1 -> ch2 initializes [161, 1, 2]
    fresh_out = w / "t2_f06_01_fresh_out.img"
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700)
        + ["snap:ch@2950"]
        + _press_seq("ENTER", 3100) + _press_seq("BACK", 4600)
    )
    sim_fresh = ec.run_fw_sim(img, events=evs, end_ms=4850, san=True, out_img=fresh_out)
    sum_fresh = ec.run_json_cmd([str(ap), "load_summary", str(fresh_out), "/audiobooks/Author/MaxBook"])

    # 2. Pre-seeded 161-chapter book: finishing ch1 increments done_chapters ONCE ([161, 1, 2], not [161, 2, 2])
    ec.run_json_cmd([str(ap), "save_summary", str(img), "/audiobooks/Author/MaxBook", "161", "0", "1"])
    sim = ec.run_fw_sim(img, events=evs, end_ms=4850, san=True, out_img=out_img)
    sum_after = ec.run_json_cmd([str(ap), "load_summary", str(out_img), "/audiobooks/Author/MaxBook"])
    ok = (
        sim_fresh["snaps"][0]["fc"] == 160
        and sum_fresh.get("got") == [161, 1, 2]
        and sim["snaps"][0]["fc"] == 160
        and sum_after.get("got") == [161, 1, 2]
    )
    return ok, f"fc={sim['snaps'][0]['fc']}, fresh={sum_fresh.get('got')}, sum_after={sum_after.get('got')}"


def t2_f06_02(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_exfat_probe()), "check_browse_filter"])
    ok = res.get("ok158") == 1 and res.get("ok159") == 1 and res.get("ok160") == 0
    return ok, f"res={res}"


def t2_f06_03(w: Path) -> Tuple[bool, str]:
    lld, _ = ec.find_arm_and_wasm_linkers()
    readelf, nm = ec.find_llvm_tools()
    if not readelf or not nm or not lld:
        return False, f"missing toolchain: ld.lld={lld}, readelf={readelf}, nm={nm}"
    msgs = []
    for label, bt_val, extra in (
        ("BT=1", 1, ["BT=1"]),
        ("BT=0", 0, ["BT=0"]),
        ("BT=1_BENCH=1", 1, ["BT=1", "BENCH=1"]),
    ):
        bdir = w / f"arm_{label}_chk"
        res = subprocess.run(
            ["make", "-C", str(ec.OPEN_FW_DIR)] + extra + [f"LLD={lld}", f"BUILD_DIR={bdir}", f"{bdir}/open_fw.elf"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=300.0,
        )
        if res.returncode != 0:
            return False, f"{label} failed: {res.stderr[-200:]}"
        ok_e, msg_e = ec.check_elf_bss_hi(bdir / "open_fw.elf", bt=bt_val)
        if not ok_e:
            return False, f"{label}: {msg_e}"
        msgs.append(f"{label}: {msg_e}")
    return True, "; ".join(msgs)


def t2_f06_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f06_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    cwx = ec.build_cwx1([(0, 400, 0, 1, "hi")])
    for i in range(1, 194):
        b.write_bytes("/record", f"R_{i:03d}.cwx", cwx)
    b.write_bytes("/record", "R_193.wav", ec.build_pcm_wav(1.0))
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300) + ["snap:f@2600"], end_ms=2700, san=True)
    ok = len(sim["files"]) == 1 and sim["files"][0]["fn"] == "R_193.wav" and sim["files"][0]["tr"] == 1
    return ok, f"files={sim['files']}"


def t2_f06_05(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_m2_struct_probe())])
    ok = res.get("sizeof_wav_loc") == 12 and res.get("bit31_ok") == 1
    return ok, f"m2_struct={res}"


# =============================================================================
# Feature #7 Boundaries
# =============================================================================

def t2_f07_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f07_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/Book/SubSub", "extra.wav", ec.build_pcm_wav(1.0))
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, end_ms=2500)
    ok = sim["books_count"] == 0
    return ok, f"books_count={sim['books_count']}"


def t2_f07_02(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f07_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Mixed", "direct.wav", wav)
    b.write_bytes("/audiobooks/Mixed/SubBook", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:root@2700"], end_ms=2800, san=True)
    ok = sim["sd_ok"] == 1 and sim["books_count"] >= 1
    return ok, f"books_count={sim['books_count']}, files={[f['fn'] for f in sim['files']]}"


def t2_f07_03(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f07_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav = ec.build_pcm_wav(0.5)
    for i in range(1, 131):
        b.write_bytes(f"/music/Art{(i % 10) + 1}/Alb{i:03d}", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, end_ms=2800, san=True)
    ok = sim["sd_ok"] == 1 and sim["music_count"] == 130
    return ok, f"sd_ok={sim['sd_ok']}, music_count={sim['music_count']}"


def t2_f07_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f07_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/CorruptDir", "01.wav", ec.build_pcm_wav(1.0))
    # Zero out FirstCluster of CorruptDir in /audiobooks/Author
    raw = bytearray(img.read_bytes())
    idx = raw.find(b"C\x00o\x00r\x00r\x00u\x00p\x00t\x00D\x00i\x00r\x00")
    assert idx >= 0
    c0_off = idx - 2 - 32
    e85_off = c0_off - 32
    struct.pack_into("<I", raw, c0_off + 20, 0)
    cs = ec._exfat_set_checksum(bytes(raw[e85_off : e85_off + 96]))
    struct.pack_into("<H", raw, e85_off + 2, cs)
    img.write_bytes(bytes(raw))

    sim = ec.run_fw_sim(img, end_ms=2500, san=True)
    ok = sim["sd_ok"] == 1 and sim["books_count"] == 0
    return ok, f"books_count={sim['books_count']}"


def t2_f07_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f07_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.mkdir("/record")
    sim = ec.run_fw_sim(img, end_ms=2500)
    ok = sim["books_count"] == 0 and sim["music_count"] == 0
    return ok, f"books={sim['books_count']}, music={sim['music_count']}"


# =============================================================================
# Feature #8 Boundaries
# =============================================================================

def t2_f08_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f08_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Zola/Germinal", "01.wav", wav)
    b.write_bytes("/audiobooks/other_user/Notes", "01.wav", wav)
    b.write_bytes("/audiobooks/FlatBook", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:root@2700"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=2800)
    names = [f["fn"] for f in sim["files"]]
    ok = names == ["other_user", "Zola", "Other"]
    return ok, f"names={names}"


def t2_f08_02(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f08_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/FlatBook", "01.wav", ec.build_pcm_wav(1.0))
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:root@2700"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=2800)
    names = [f["fn"] for f in sim["files"]]
    ok = sim["books_count"] == 1 and names == ["Other"]
    return ok, f"books={sim['books_count']}, names={names}"


def t2_f08_03(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f08_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/music", "song1.wav", wav)
    b.write_bytes("/music", "song2.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:root@2700"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=2800)
    names = [f["fn"] for f in sim["files"]]
    ok = len(names) == 3 and "Shuffle" in names[0] and "Other" in names[1] and "Loose" in names[2]
    return ok, f"names={names}"


def t2_f08_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f08_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/Book", "notes.mp3", b"ID3")
    b.write_bytes("/audiobooks/Author/Book", "readme.html", b"<html></html>")
    b.write_bytes("/audiobooks/Author/Book", ".hidden.wav", ec.build_pcm_wav(1.0))
    b.write_bytes("/audiobooks/Author/Book", "._mac.wav", ec.build_pcm_wav(1.0))
    sim = ec.run_fw_sim(img, end_ms=2500)
    ok = sim["books_count"] == 0
    return ok, f"books_count={sim['books_count']}"


def t2_f08_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f08_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/music/Loose tracks", "01.wav", wav)
    b.write_bytes("/music", "a.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:root@2700"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=2800, san=True)
    names = [f["fn"] for f in sim["files"]]

    # Also verify loose one-chapter books in /audiobooks retain individual bookmarks & don't auto-advance into siblings
    lb_img = w / "t2_f08_05_lb.img"
    lb_out = w / "t2_f08_05_lb_out.img"
    bl = ec.ExfatImageBuilder(lb_img, size_mb=8)
    w_long = ec.build_pcm_wav(10.0)
    bl.write_bytes("/audiobooks", "A.wav", w_long)
    bl.write_bytes("/audiobooks", "B.wav", w_long)
    evs_lb = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("ENTER", 2650) + _press_seq("ENTER", 2800)
        + ["snap:play_a@6200"]
        + _press_seq("BACK", 6300)
        + _press_seq("RIGHT", 6500) + _press_seq("ENTER", 6700)
        + ["snap:play_b@9100"]
        + _press_seq("BACK", 9200)
        + _press_seq("LEFT", 9400) + _press_seq("ENTER", 9600)
        + ["snap:reopen_a@9850"]
    )
    sim_lb = ec.run_fw_sim(lb_img, events=evs_lb, end_ms=10100, out_img=lb_out)
    sn_lb = {s["tag"]: s for s in sim_lb["snaps"]}
    reopen_pos = sn_lb.get("reopen_a", {}).get("pos", 0)
    a_files = [f for f in sim_lb["files"] if f["fn"] == "A.wav"]
    b_files = [f for f in sim_lb["files"] if f["fn"] == "B.wav"]
    lb_ok = (
        sn_lb.get("play_a", {}).get("scr") == 4
        and sn_lb.get("play_a", {}).get("player_date") == "A"
        and sn_lb.get("play_b", {}).get("scr") == 4
        and sn_lb.get("play_b", {}).get("player_date") == "B"
        and sn_lb.get("reopen_a", {}).get("scr") == 4
        and reopen_pos >= 2
        and len(a_files) == 1 and a_files[0]["mark"] == 1 and a_files[0]["res"] >= 2
        and len(b_files) == 1 and b_files[0]["mark"] == 1 and b_files[0]["res"] >= 1
    )
    ok = sum(1 for n in names if "Loose" in n) == 2 and lb_ok
    return ok, f"names={names}, reopen_pos={reopen_pos}, a_files={a_files}, b_files={b_files}"


# =============================================================================
# Feature #9 Boundaries
# =============================================================================

def t2_f09_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f09_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    ts = _dos_ts(2026, 11, 20, 12, 0)
    b.write_bytes("/record", "A.wav", wav, ts)
    b.write_bytes("/record-ns", "B.wav", wav, ts)
    s1 = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300), end_ms=2600)
    s2 = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300), end_ms=2600)
    n1 = [f["fn"] for f in s1["files"]]
    n2 = [f["fn"] for f in s2["files"]]
    ok = len(n1) == 2 and n1 == n2
    return ok, f"n1={n1}, n2={n2}"


def t2_f09_02(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f09_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/record", "REC_1.wav", wav, _dos_ts(2026, 11, 30, 12, 0))
    b.write_bytes("/record-ns", "OLD.wav", wav, 0)
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300), end_ms=2600)
    names = [f["fn"] for f in sim["files"]]
    ok = names == ["REC_1.wav", "OLD.wav"]
    return ok, f"names={names}"


def _nat_cmp_ci(a: str, b: str) -> int:
    def _toks(s: str) -> List[Tuple[int, Any]]:
        out: List[Tuple[int, Any]] = []
        for p in re.split(r"(\d+)", s):
            if not p:
                continue
            if p.isdigit():
                out.append((0, int(p)))
            else:
                out.append((1, p.lower()))
        return out

    ta, tb = _toks(a), _toks(b)
    for xa, xb in zip(ta, tb):
        if xa != xb:
            return -1 if xa < xb else 1
    return -1 if len(ta) < len(tb) else (1 if len(ta) > len(tb) else 0)


def t2_f09_03(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f09_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav = ec.build_pcm_wav(0.5)
    expected_entries: List[Tuple[int, str, Tuple[int, int, int, int, int, int]]] = []
    for i in range(1, 101):
        yr, mo, dy, hr, mn, sc = 2026, 11, 1 + (i // 5), i % 24, 0, 0
        fn = f"R_{i:03d}.wav"
        b.write_bytes("/record", fn, wav, _dos_ts(yr, mo, dy, hr, mn, sc))
        expected_entries.append((1, fn, (yr, mo, dy, hr, mn, sc)))
    for i in range(1, 81):
        yr, mo, dy, hr, mn, sc = 2026, 11, 25, i % 24, i % 60, 0
        fn = f"N_{i:03d}.wav"
        b.write_bytes("/record-ns", fn, wav, _dos_ts(yr, mo, dy, hr, mn, sc))
        expected_entries.append((0, fn, (yr, mo, dy, hr, mn, sc)))

    def _cmp_desc(a: Tuple[int, str, Tuple[int, int, int, int, int, int]],
                  c: Tuple[int, str, Tuple[int, int, int, int, int, int]]) -> int:
        if a[2] != c[2]:
            return -1 if a[2] > c[2] else 1
        nc = _nat_cmp_ci(c[1], a[1])
        if nc != 0:
            return nc
        if a[0] != c[0]:
            return -1 if a[0] > c[0] else 1
        return 0

    expected_160 = sorted(expected_entries, key=cmp_to_key(_cmp_desc))[:160]
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300), end_ms=2800, san=True)
    got_160 = [(f["rec"], f["fn"], tuple(f["dt"])) for f in sim["files"]]
    ok = len(got_160) == 160 and got_160 == expected_160
    return ok, f"len={len(got_160)}, exact_match={got_160 == expected_160}, first={got_160[:2]}, exp_first={expected_160[:2]}"


def t2_f09_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f09_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/record", "Memo.wav", wav, _dos_ts(2026, 11, 1, 10, 0))
    b.write_bytes("/record-ns", "Memo.wav", wav, _dos_ts(2026, 11, 5, 10, 0))
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300), end_ms=2600)
    files = sim["files"]
    xr = ec.run_json_cmd([str(ec.PROBES.get_xrec_probe()), "ls_and_put", str(img)])
    ok = (
        len(files) == 2
        and files[0]["rec"] == 0 and files[1]["rec"] == 1
        and xr["ls"].count("Memo.wav") == 1
    )
    return ok, f"files={files}, ls={xr['ls']!r}"


def t2_f09_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f09_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_1.wav", ec.build_pcm_wav(1.0))
    sim = ec.run_fw_sim(img, events=_press_seq("ENTER", 2300), end_ms=2600)
    ok = [f["fn"] for f in sim["files"]] == ["REC_1.wav"]
    return ok, f"files={sim['files']}"


# =============================================================================
# Feature #10 Boundaries
# =============================================================================

def _open_book_disp(img: Path, n_items: int) -> Tuple[List[str], List[str]]:
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + ["snap:r0@2900"]
    t = 3050
    for i in range(1, n_items):
        evs += _press_seq("RIGHT", t) + [f"snap:r{i}@{t + 120}"]
        t += 200
    sim = ec.run_fw_sim(img, events=evs, end_ms=t + 100)
    raw = [f["fn"] for f in sim["files"]]
    disp = []
    for s in sim["snaps"]:
        rel = s["sel"] - s["scroll"]
        if 0 <= rel < 3:
            disp.append(s["rows"][rel]["n"])
    return raw, disp


def t2_f10_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f10_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for fn in ("100.wav", "19.wav", "010.wav", "2.wav", "002.wav"):
        b.write_bytes("/audiobooks/Author/Zeros", fn, wav)
    ec.PROBES.get_m2_struct_probe()
    raw, _ = _open_book_disp(img, 5)
    # Numeric values 2, 2, 10, 19, 100
    if len(raw) != 5 or not all(fn.endswith(".wav") and fn.split(".")[0].isdigit() for fn in raw):
        return False, f"raw={raw}"
    nums = [int(fn.split(".")[0]) for fn in raw]
    ok = nums == [2, 2, 10, 19, 100]
    return ok, f"raw={raw}"


def t2_f10_02(w: Path) -> Tuple[bool, str]:
    img1 = w / "t2_f10_02a.img"
    b1 = ec.ExfatImageBuilder(img1, size_mb=8)
    b1.write_bytes("/audiobooks/Author/Single", "01_Intro.wav", ec.build_pcm_wav(1.0))
    ec.PROBES.get_m2_struct_probe()
    _, d1 = _open_book_disp(img1, 1)

    img2 = w / "t2_f10_02b.img"
    b2 = ec.ExfatImageBuilder(img2, size_mb=8)
    b2.write_bytes("/audiobooks/Author/Col", "01_Intro.wav", ec.build_pcm_wav(1.0))
    b2.write_bytes("/audiobooks/Author/Col", "02_Intro.wav", ec.build_pcm_wav(1.0))
    _, d2 = _open_book_disp(img2, 2)
    ok = d1 == ["Intro"] and d2 == ["01 Intro", "02 Intro"]
    return ok, f"d1={d1}, d2={d2}"


def t2_f10_03(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f10_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Author/Digits", "01.wav", wav)
    b.write_bytes("/audiobooks/Author/Digits", "02.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    _, disp = _open_book_disp(img, 2)
    ok = disp == ["01", "02"]
    return ok, f"disp={disp}"


def t2_f10_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f10_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Author/Chronicles", "01 Dark Night.wav", wav)
    b.write_bytes("/audiobooks/Author/Chronicles", "02 Dark Ages.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    _, disp = _open_book_disp(img, 2)
    ok = disp == ["Dark Night", "Dark Ages"]
    return ok, f"disp={disp}"


def t2_f10_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f10_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/Space", "01__My___Song.WAV", ec.build_pcm_wav(1.0))
    ec.PROBES.get_m2_struct_probe()
    _, disp = _open_book_disp(img, 1)
    ok = disp == ["My Song"]
    return ok, f"disp={disp}"


# =============================================================================
# Feature #11 Boundaries
# =============================================================================

def t2_f11_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f11_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/music/Art/Alb", "01_Only.wav", ec.build_pcm_wav(2.0))
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2700)
        + _press_seq("RIGHT", 2900, 60) + _press_seq("LEFT", 3100, 60) + ["snap:still@3300"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3400, san=True)
    s = sim["snaps"][0]
    ok = s["scr"] == 4 and len(s["player_date"]) > 0 and "Only" in s["player_date"]
    return ok, f"scr={s['scr']}, snap={s['player_date']!r}"


def t2_f11_02(w: Path) -> Tuple[bool, str]:
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    for n in (2, 3):
        img = w / f"t2_f11_02_{n}.img"
        b = ec.ExfatImageBuilder(img, size_mb=8)
        wav = ec.build_pcm_wav(1.0)
        for t in range(1, n + 1):
            b.write_bytes("/music/Art/Alb", f"{t:02d}_T{t}.wav", wav)
        evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2700) + ["snap:s0@2900"]
        tm = 3050
        for i in range(1, n):
            evs += _press_seq("RIGHT", tm, 60) + [f"snap:s{i}@{tm + 140}"]
            tm += 200
        sim = ec.run_fw_sim(img, events=evs, end_ms=tm + 100)
        got = [s["player_date"] for s in sim["snaps"]]
        if any(s["scr"] != 4 or len(s["player_date"]) == 0 for s in sim["snaps"]) or len(set(got)) != n:
            return False, f"N={n} invalid/duplicate tracks: scrs={[s['scr'] for s in sim['snaps']]}, got={got}"
    return True, "N=2 and N=3 Feistel cycle-walking visit all items with zero repeats"


def t2_f11_03(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f11_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav = ec.build_pcm_wav(0.5)
    # 16 artists x 8 tracks = 128 tracks with colliding album display title ("Greatest Hits")
    for a in range(16):
        for t in range(1, 9):
            b.write_bytes(f"/music/Art{a+1:02d}/Greatest Hits", f"{t:02d}_A{a+1:02d}T{t}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2700) + ["snap:f0@2900"]
    tm = 3050
    for i in range(1, 128):
        evs += _press_seq("RIGHT", tm, 50) + [f"snap:f{i}@{tm + 130}"]
        tm += 160
    for i in range(126, -1, -1):
        evs += _press_seq("LEFT", tm, 50) + [f"snap:r{i}@{tm + 130}"]
        tm += 160
    sim = ec.run_fw_sim(img, events=evs, end_ms=tm + 100, san=True, timeout=180.0)
    snaps = sim["snaps"]
    fwd = [(s["play_bar_l"], s["player_date"]) for s in snaps[:128]]
    rev = [(s["play_bar_l"], s["player_date"]) for s in snaps[128:]]
    all_ok = all(s["scr"] == 4 and len(s["player_date"]) > 0 for s in snaps)
    ok = (
        all_ok
        and len(fwd) == 128
        and len(set(fwd)) == 128
        and len(rev) == 127
        and rev == list(reversed(fwd[:-1]))
    )
    return ok, f"N=128 fwd_unique={len(set(fwd))}/128, rev_match={rev == list(reversed(fwd[:-1]))}, scrs={ {s['scr'] for s in snaps} }"


def t2_f11_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f11_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=32)
    wav = ec.build_pcm_wav(0.5)
    album_tracks = [12] * 18 + [10, 10, 12]  # 248 tracks (>160 cap) across colliding album names
    colliding = ("Greatest Hits", "Best Of")
    for idx, cnt in enumerate(album_tracks):
        art = f"Art{(idx // 2) + 1:02d}"
        alb = colliding[idx % 2]
        for t in range(1, cnt + 1):
            b.write_bytes(f"/music/{art}/{alb}", f"{t:02d}_A{idx+1:02d}T{t:02d}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:mroot@2700"] + _press_seq("ENTER", 2850) + ["snap:f0@3050"]
    tm = 3200
    for i in range(1, 248):
        evs += _press_seq("RIGHT", tm, 50) + [f"snap:f{i}@{tm + 130}"]
        tm += 160
    for i in range(246, -1, -1):
        evs += _press_seq("LEFT", tm, 50) + [f"snap:r{i}@{tm + 130}"]
        tm += 160
    sim = ec.run_fw_sim(img, events=evs, end_ms=tm + 100, san=True, timeout=240.0)
    foot = sim["snaps"][0]["footer"]
    fwd = [(s["play_bar_l"], s["player_date"]) for s in sim["snaps"][1:249]]
    rev = [(s["play_bar_l"], s["player_date"]) for s in sim["snaps"][249:]]
    ok = (
        sim["snaps"][0]["scr"] == 3
        and "248" in foot
        and len(fwd) == 248
        and all(s["scr"] == 4 and len(s["player_date"]) > 0 for s in sim["snaps"][1:])
        and len(set(fwd)) == 248
        and len(rev) == 247
        and rev == list(reversed(fwd[:-1]))
    )
    return ok, f"root_scr={sim['snaps'][0]['scr']}, foot={foot!r}, unique={len(set(fwd))}/248, rev_match={rev == list(reversed(fwd[:-1]))}"


def t2_f11_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f11_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(2.0)
    for t in range(1, 4):
        b.write_bytes("/music/Art/Alb", f"{t:02d}_T{t}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2700) + ["snap:s0@2900"] + _press_seq("LEFT", 3050, 60) + ["snap:after_prev@3250"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3400, san=True)
    s0, s1 = sim["snaps"]
    ok = s0["scr"] == 4 and s1["scr"] == 4 and len(s0["player_date"]) > 0 and s0["player_date"] == s1["player_date"]
    return ok, f"scrs=({s0['scr']},{s1['scr']}), s0={s0['player_date']!r}, s1={s1['player_date']!r}"


# =============================================================================
# Feature #12 Boundaries
# =============================================================================

def t2_f12_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f12_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Austen/Emma", "01.wav", ec.build_pcm_wav(1.0))
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("VOL_UP", 2700) + ["snap:top@2900"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3000)
    s = sim["snaps"][0]
    ok = s["sel"] == 0 and s["scroll"] == 0
    return ok, f"sel={s['sel']}, scroll={s['scroll']}"


def t2_f12_02(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f12_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Austen/Emma", "01.wav", wav)
    b.write_bytes("/audiobooks/Pinocchio", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("VOL_DOWN", 2700) + _press_seq("VOL_DOWN", 2900) + ["snap:bot@3100"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3200)
    s = sim["snaps"][0]
    ok = s["sel"] == 1 and sim["files"][1]["fn"] == "Other"
    return ok, f"sel={s['sel']}, files={[f['fn'] for f in sim['files']]}"


def t2_f12_03(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f12_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/music/Group/Live Set 01", "01.wav", ec.build_pcm_wav(1.0))
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("RIGHT", 2700) + _press_seq("VOL_UP", 2900) + ["snap:top@3100"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3200)
    s = sim["snaps"][0]
    ok = s["sel"] == 0 and s["scroll"] == 0
    return ok, f"sel={s['sel']}, scroll={s['scroll']}"


def t2_f12_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f12_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Austen/Emma", "01.wav", wav)
    b.write_bytes("/audiobooks/Stevenson/Jekyll", "01.wav", wav)
    b.write_bytes("/audiobooks/Stevenson/Treasure", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("VOL_DOWN", 2700) + ["snap:author@2810"] + _press_seq("ENTER", 2840) + ["snap:books@2980"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3000)
    root, s = sim["snaps"]
    ok = (root["sel"] == 1 and "Stevenson" in root["rows"][root["sel"]]["n"]
          and s["fc"] == 2 and s["sel"] == 0 and "Jekyll" in s["rows"][0]["n"] and "Treasure" in s["rows"][1]["n"])
    return ok, f"scroll={s['scroll']}, sel={s['sel']}, rows={s['rows']}"


def t2_f12_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f12_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(3.0)
    for i in range(1, 16):
        b.write_bytes("/music/Art/Alb", f"{i:02d}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("RIGHT", 2700) + _press_seq("ENTER", 2900)
        + ["mark_reads:vd0@3090"]
        + _press_seq("VOL_DOWN", 3100, 40)
        + ["mark_reads:vd40@3175", "key:RIGHT@3185", "mark_reads:rep_start@3220", "key:NONE@3900", "mark_reads:t0@3905", "mark_reads:t40@3945", "mark_reads:t85@4020"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=4120)
    marks = {m["tag"]: m for m in sim["marks"]}
    during_jump_rep = (marks["vd40"]["reads"] - marks["vd0"]["reads"]) + (marks["t0"]["reads"] - marks["rep_start"]["reads"])
    d40 = marks["t40"]["reads"] - marks["t0"]["reads"]
    d85 = marks["t85"]["reads"] - marks["t40"]["reads"]
    d85_cls = {k: marks["t85"]["cls"][k] - marks["t40"]["cls"][k] for k in marks["t40"]["cls"]}
    ok = (
        during_jump_rep == 0
        and d40 == 0
        and d85 > 0
        and d85_cls.get("wav_hdr") == 1
        and d85_cls.get("wav_data") == 0
    )
    return ok, f"during_jump_rep={during_jump_rep}, d40={d40}, d85={d85}, d85_cls={d85_cls}"


# =============================================================================
# Feature #13 Boundaries
# =============================================================================

def t2_f13_01(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "fonts"])
    sm_ok = all(g["ok"] == 1 and 0 < g["w"] <= 14 and 0 < g["h"] <= 14 for g in res["sm"])
    md_ok = all(g["ok"] == 1 and 0 < g["w"] <= 18 and 0 < g["h"] <= 16 for g in res["md"])
    return sm_ok and md_ok, f"sm={res['sm']}, md={res['md']}"


def t2_f13_02(w: Path) -> Tuple[bool, str]:
    # Verify high-bit UTF-8 rendering in ui_font_md
    res = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "fonts"])
    sp = {g["cp"]: g for g in res["sparse"]}
    ok = all(sp.get(cp, {}).get("ok") == 1 and sp[cp]["w"] > 0 for cp in (0x0218, 0x041A, 0x010C, 0x00F6))
    return ok, f"sparse={res['sparse']}"


def t2_f13_03(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "fonts"])
    sp = {g["cp"]: g for g in res["sparse"]}
    ok = all(sp.get(cp, {}).get("ok") == 1 and sp[cp]["w"] > 0 for cp in (0x0218, 0x2713, 0xE000, 0xE006))
    return ok, f"sparse={res['sparse']}"


def t2_f13_04(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "fonts"])
    md = {g["cp"]: g for g in res["md"]}
    ok = md[0xE001]["mid_aa"] > 0 and md[0xE001]["full_aa"] > 0 and md[0xE005]["mid_aa"] > 0
    return ok, f"book={md[0xE001]}, shuffle={md[0xE005]}"


def t2_f13_05(w: Path) -> Tuple[bool, str]:
    r0 = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(0)), "fonts"])
    r1 = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "fonts"])
    ok = r0["sm"] == r1["sm"] and len(r0["md"]) == len(r1["md"]) and all(g["ok"] == 1 for g in r0["md"])
    return ok, f"bt0_ok={all(g['ok']==1 for g in r0['md'])}, bt1_ok={all(g['ok']==1 for g in r1['md'])}"


# =============================================================================
# Feature #14 Boundaries
# =============================================================================

def t2_f14_01(w: Path) -> Tuple[bool, str]:
    r = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "home", "1", "3", "0", "0"])
    vis = [t for t in r["tiles"] if not t["hid"]]
    xs = [t["x"] for t in vis]
    ws = [t["w"] for t in vis]
    gaps = [xs[i + 1] - (xs[i] + ws[i]) for i in range(len(vis) - 1)]
    ok = xs == [3, 35, 66, 97, 128] and ws == [30, 29, 29, 29, 29] and gaps == [2, 2, 2, 2] and (xs[-1] + ws[-1] == 157)
    return ok, f"xs={xs}, ws={ws}, gaps={gaps}"


def t2_f14_02(w: Path) -> Tuple[bool, str]:
    r = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "home", "0", "3", "5", "5"])
    ok = r["vis_n"] == 4 and any(t["focus_bar"] > 0 for t in r["tiles"][:4])
    return ok, f"vis_n={r['vis_n']}, focus={[t['focus_bar'] for t in r['tiles'][:4]]}"


def t2_f14_03(w: Path) -> Tuple[bool, str]:
    r = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "home", "1", "3", "5", "5", "2", "0", "0", "0", "0", "0", "1"])
    ic = r["tiles"][5]["ic"]
    ok = "%" not in ic and "BT" not in ic and r["vis_n"] == 6
    return ok, f"sync_ic={ic!r}"


def t2_f14_04(w: Path) -> Tuple[bool, str]:
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    m3_ok = (
        m3.get("home_books_dot") == 1
        and m3.get("home_books_obj_w", 999) <= 154
        and m3.get("home_books_obj_h", 999) <= 16      # one ui_font_sm line box (16 px): the detail never wraps
        and m3.get("home_books_tw", 999) <= 154
        and ("..." in m3.get("home_books_long", "") or "\u2026" in m3.get("home_books_long", ""))
        and "1:15:28" in m3.get("home_last_d1", "")
    )
    if not m3_ok:
        return False, f"m3 long Home detail failed: {m3}"
    img = w / "t2_f14_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/An Extremely Long Audiobook Title That Exceeds Screen", "01.wav", ec.build_pcm_wav(1.0))
    ec.PROBES.get_m2_struct_probe()
    ofl2 = ec.build_ofl2(1, [("", "", 0, 0, 0, 0, 0), ("/audiobooks/Author/An Extremely Long Audiobook Title That Exceeds Screen", "01.wav", 4528, 1, 10, 1, 0), ("", "", 0, 0, 0, 0, 0)])
    b.write_bytes("/cassini", "last_loc.bin", ofl2)
    sim = ec.run_fw_sim(img, events=_press_seq("RIGHT", 2300) + ["snap:hb@2500"], end_ms=2600)
    s = sim["snaps"][0]
    d0 = s["home_d1"][0]
    d2 = s["home_d1"][2]
    ok = (
        d0.startswith("An Extremely")
        and ("..." in d0 or "\u2026" in d0)
        and d2.startswith("An Extremely")
        and ("..." in d2 or "\u2026" in d2)
        and s["home_d1_w"][2] <= 154
        and s["home_d1_h"][2] <= 16        # one ui_font_sm line box
        and s["home_d1_tw"][2] <= 154
        and s["home_d1_dot"][2] == 1
    )
    return ok, f"d0={d0!r}, d2={d2!r}, w={s['home_d1_w'][2]}, h={s['home_d1_h'][2]}, tw={s['home_d1_tw'][2]}, dot={s['home_d1_dot'][2]}"


def t2_f14_05(w: Path) -> Tuple[bool, str]:
    r = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(0)), "home", "1", "3", "5", "5"])
    sync = r["tiles"][5]
    ok = r["vis_n"] == 6 and "Zirmeto_1D" in (sync["d0"] + " " + sync["d1"])
    return ok, f"vis_n={r['vis_n']}, sync={sync}"


# =============================================================================
# Feature #15 Boundaries
# =============================================================================

def t2_f15_01(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f15_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Fyodor Mikhailovich Dostoevsky/Crime", "01.wav", ec.build_pcm_wav(1.0))
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:root@2700"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=2800, san=True)
    s = sim["snaps"][0]
    r0 = s["rows"][0]["n"]
    ok = s["scr"] == 3 and "FYODOR" in r0.upper() and 0 < s["row0_tw"] <= 132
    return ok, f"scr={s['scr']}, r0={r0!r}, row0_tw={s['row0_tw']}"


def t2_f15_02(w: Path) -> Tuple[bool, str]:
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    if "Resume" not in m3.get("foot_short", "") or m3.get("foot_short_w", 999) > 152:
        return False, f"foot_short failed: {m3.get('foot_short')!r} ({m3.get('foot_short_w')})"
    if m3.get("foot_long_w", 999) > 154 or (m3.get("foot_long_w", 999) > 152 and "\u25b6" not in m3.get("foot_long", "")):
        return False, f"foot_long failed: {m3.get('foot_long')!r} ({m3.get('foot_long_w')})"
    p = ec.PROBES.get_ui_probe(1)
    # FR (2) and RU (17) exceed 152 px with full Resume word and trigger compact ▶ fallback; DE (4) fits <= 152 px
    r_fr = ec.run_json_cmd([str(p), "files_render", "2", "0"])
    r_de = ec.run_json_cmd([str(p), "files_render", "4", "0"])
    r_ru = ec.run_json_cmd([str(p), "files_render", "17", "0"])
    ok = (
        r_fr["foot_w"] <= 154 and "\u25b6" in r_fr["foot"]
        and r_ru["foot_w"] <= 154 and "\u25b6" in r_ru["foot"]
        and (r_de["foot_w"] <= 152 or ("\u25b6" in r_de["foot"] and r_de["foot_w"] <= 154))
    )
    return ok, f"short={m3['foot_short']!r}({m3['foot_short_w']}), fr={r_fr['foot']!r}({r_fr['foot_w']}), de={r_de['foot']!r}({r_de['foot_w']}), ru={r_ru['foot']!r}({r_ru['foot_w']})"


def t2_f15_03(w: Path) -> Tuple[bool, str]:
    r = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "files_render", "0", "0"])
    bar_l_end = r["bar_l_x"] + min(r["bar_l_w"], r["bar_l_obj_w"])
    right_lim = min(r["clk_x"], r["hp_x"]) if r["hp_x"] > 0 else r["clk_x"]
    clk_hp_ok = (r["hp_x"] == 0) or ((r["clk_x"] + r["clk_tw"]) <= r["hp_x"]) or ((r["hp_x"] + r["hp_w"]) <= r["clk_x"])
    ok = (
        bar_l_end <= r["sub_x"]
        and (r["sub_x"] + r["sub_w"]) <= right_lim
        and clk_hp_ok
        and ("..." in r["bar_l"] or "\u2026" in r["bar_l"])
    )
    return ok, f"r={r}"


def t2_f15_04(w: Path) -> Tuple[bool, str]:
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    ok = m3.get("grp_r1_col") == ec.UI_COL_DIM
    return ok, f"grp_r1_col={hex(m3.get('grp_r1_col', 0))}"


def t2_f15_05(w: Path) -> Tuple[bool, str]:
    # Verify scrollbar thumb bounds across 1, 4, 160 items via ui_screens.c contract + fw_sim
    p = ec.PROBES.get_ui_probe(1)
    for cnt, sel, scr in ((1, 0, 0), (4, 0, 0), (160, 0, 0), (160, 159, 157)):
        r = ec.run_json_cmd([str(p), "files_render", "0", "0", str(cnt), str(sel), str(scr)])
        th = r["thumb_h"]
        abs_y = r["track_y"] + r["thumb_y"]
        if not (6 <= th <= 50) or not (15 <= abs_y <= 65 - th):
            return False, f"ui_probe ({cnt},{sel},{scr}): th={th}, abs_y={abs_y}, r={r}"
        if cnt == 1 and th != 50:
            return False, f"total=1 expected thumb_h==50, got {th}"
        if cnt == 160 and th != 6:
            return False, f"total=160 expected thumb_h==6, got {th}"
    img = w / "t2_f15_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav = ec.build_pcm_wav(0.5)
    for i in range(1, 161):
        b.write_bytes("/audiobooks/Author/BigBook", f"{i:03d}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + ["snap:s@2950"], end_ms=3050, san=True)
    s = sim["snaps"][0]
    abs_y = s["track_y"] + s["scroll_y"]
    ok = s["scr"] == 3 and s["fc"] == 160 and (6 <= s["scroll_h"] <= 50) and (15 <= abs_y <= 65 - s["scroll_h"])
    return ok, f"scr={s['scr']}, fc={s['fc']}, scroll_h={s['scroll_h']}, abs_y={abs_y}"


# =============================================================================
# Feature #16 Boundaries
# =============================================================================

def t2_f16_01(w: Path) -> Tuple[bool, str]:
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    # headphones in: the icon shows in the player's status bar and the text left of it ends before it
    ok = "3/10" in m3.get("pb_l", "") and m3.get("pb_hp_hid") == 0
    return ok, f"pb_l={m3.get('pb_l')!r}, pb_hp_hid={m3.get('pb_hp_hid')!r}"


def t2_f16_02(w: Path) -> Tuple[bool, str]:
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    v4_lbl = m3.get("vol4_lbl", "")
    m3_ok = (
        m3.get("vol4_bg") == ec.UI_COL_TEXT
        and m3.get("vol4_fg") == ec.UI_COL_BLACK
        and ("\ue006 " in v4_lbl or "HP " in v4_lbl or "SPK " in v4_lbl)
        and m3.get("scrub4_lbl") == "4\u00d7"
        and m3.get("scrub4_bg") == ec.UI_COL_TILE
        and m3.get("scrub4_fg") == ec.UI_COL_AMBER
    )
    if not m3_ok:
        return False, f"m3 vol_hi/scrub4 pill mismatch: {m3}"
    img = w / "t2_f16_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/Book", "01.wav", ec.build_pcm_wav(20.0))
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _press_seq("ENTER", 2900)
        # hold RIGHT into the dial (2x), one tap (4x), then VOL+: the volume overlay for 1.5 s, then the speed pill
        + _hold_seq("RIGHT", 3050, 420) + _press_seq("RIGHT", 3520)
        + _press_seq("VOL_UP", 3650) + ["snap:vol@3800"] + ["snap:after@5500"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=5600)
    if len(sim["snaps"]) != 2:
        return False, f"expected 2 snaps, got {len(sim['snaps'])}"
    s_vol, s_aft = sim["snaps"]
    sv_lbl = s_vol.get("vol_lbl", "")
    ok = (
        s_vol["scr"] == 4 and s_aft["scr"] == 4
        and s_vol["pstate"] == 0 and s_aft["pstate"] == 0
        and s_vol["pscrub"] == 4 and s_aft["pscrub"] == 4
        and s_vol["play_vol_hi"] == 1
        and s_vol["vol_pill_bg"] == ec.UI_COL_TEXT
        and s_vol["vol_pill_fg"] == ec.UI_COL_BLACK
        and ("\ue006 " in sv_lbl or "SPK " in sv_lbl or "HP " in sv_lbl)
        and s_aft["play_vol_hi"] == 0
        and s_aft["vol_pill_bg"] == ec.UI_COL_TILE
        and s_aft["vol_pill_fg"] == ec.UI_COL_AMBER
        and s_aft["vol_lbl"] == "4\u00d7"
    )
    return ok, f"vol={s_vol}, after={s_aft}"


def t2_f16_03(w: Path) -> Tuple[bool, str]:
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    ok = (
        "1:02:03" in m3.get("shuf_cwx_l", "")
        and "\ue005" in (m3.get("shuf_cwx_l", "") + " " + m3.get("shuf_cwx_sub", ""))
        and ("1:30:00" in m3.get("shuf_cwx_sub", "") or "1:30:00" in m3.get("shuf_cwx_l", ""))
        and 0 < m3.get("shuf_cwx_right_x", 999) <= 139
    )
    return ok, f"shuf_cwx_l={m3.get('shuf_cwx_l')!r}, shuf_cwx_sub={m3.get('shuf_cwx_sub')!r}, right_x={m3.get('shuf_cwx_right_x')}"


def t2_f16_04(w: Path) -> Tuple[bool, str]:
    m3 = ec.run_json_cmd([str(ec.PROBES.get_ui_m3_probe(1))])
    ok = "3/10" in m3.get("pb_l", "") and "Dr Jekyll" in m3.get("pb_l2", "")
    return ok, f"pb_l={m3.get('pb_l')!r}, pb_l2={m3.get('pb_l2')!r}"


def t2_f16_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f16_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/Book", "01.wav", ec.build_pcm_wav(4.0))
    b.write_bytes("/audiobooks/Author/Book", "01.cwx", ec.build_cwx1([], speakers=[], duration_ms=4000))
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _press_seq("ENTER", 2900) + ["snap:cwx@3100"] + _hold_seq("ENTER", 3200, 550) + ["snap:std@3850"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=4000)
    if len(sim["snaps"]) != 2:
        return False, f"expected 2 snaps, got {len(sim['snaps'])}"
    s0, s1 = sim["snaps"]
    ok = (
        s0["scr"] == 4 and s1["scr"] == 4
        and s0["pstate"] == 0 and s1["pstate"] == 0
        and s0["is_tr_screen"] == 1 and s1["is_tr_screen"] == 0
        and s0["player_hide_cwx"] == 0 and s1["player_hide_cwx"] == 1
        and "No speech" in s0["ptr_msg"]
        and ("1/1" in s0["ptr_bar_sub"] or "1/1" in s0["ptr_bar_l"])
        and s1["play_bar_l"] != s0["play_bar_l"]
    )
    return ok, f"s0={s0}, s1={s1}"


# =============================================================================
# Feature #17 Boundaries
# =============================================================================

def t2_f17_01(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_player_m4_probe())])
    b349 = res["b349"]
    b350x = res["b350_exact"]
    b350 = res["b350"]
    ok = (
        b349["hold"] == 0 and b349["rel"] == res["ACT_TRACK_NEXT"]
        and b349["rel_ms"] == 479 and b349["act_479"] == res["ACT_TRACK_NEXT"]
        and b350x["hold_ms"] == 480
        and b350x["act_479"] == 0
        and b350x["act_480"] == res["ACT_SEEK_FWD"]
        and b350x["rel"] == res["ACT_SEEK_STOP"]
        and b350["hold"] == res["ACT_SEEK_FWD"]
        and b350["rel"] == res["ACT_SEEK_STOP"]
        and b350["rel"] != res["ACT_TRACK_NEXT"]
    )
    return ok, f"b349={b349}, b350x={b350x}, b350={b350}"


def t2_f17_02(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f17_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(8.0)
    b.write_bytes("/music/Art/Alb", "01_A.wav", wav)
    b.write_bytes("/music/Art/Alb", "02_B.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    # Start track 2: tap LEFT at +2200ms (pos ~2s < 3s -> goes to 01_A)
    sim_lt3 = ec.run_fw_sim(
        img,
        events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("RIGHT", 2700) + _press_seq("ENTER", 2900)
        + _press_seq("RIGHT", 3100) + _press_seq("ENTER", 3300) + _press_seq("LEFT", 5500, 60) + ["snap:lt3@5700"],
        end_ms=5850,
    )
    # Start track 2: tap LEFT at +3200ms (pos ~3s >= 3s -> restarts 02_B)
    sim_ge3 = ec.run_fw_sim(
        img,
        events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("RIGHT", 2700) + _press_seq("ENTER", 2900)
        + _press_seq("RIGHT", 3100) + _press_seq("ENTER", 3300) + _press_seq("LEFT", 6600, 60) + ["snap:ge3@6800"],
        end_ms=6950,
    )
    ok = (
        sim_lt3["snaps"][0]["scr"] == 4
        and sim_ge3["snaps"][0]["scr"] == 4
        and "A" in sim_lt3["snaps"][0]["player_date"]
        and "B" in sim_ge3["snaps"][0]["player_date"]
        and sim_ge3["snaps"][0]["pos"] <= 1
    )
    return ok, f"scrs=({sim_lt3['snaps'][0]['scr']},{sim_ge3['snaps'][0]['scr']}), lt3={sim_lt3['snaps'][0]['player_date']}, ge3={sim_ge3['snaps'][0]['player_date']}@{sim_ge3['snaps'][0]['pos']}"


def t2_f17_03(w: Path) -> Tuple[bool, str]:
    res = ec.run_json_cmd([str(ec.PROBES.get_player_m4_probe())])
    ok499 = res["ok_cwx_499"]
    ok500 = res["ok_cwx_500"]
    ok = (
        ok499["held_hide"] == 0
        and ok499["held_pstate"] == 0
        and ok499["pstate"] == 1
        and ok499["hide"] == 0
        and ok500["h699"] == 0
        and ok500["p699"] == 0
        and ok500["h701"] == 1
        and ok500["p701"] == 0
        and ok500["hide_1"] == 1
        and ok500["pstate_1"] == 0
    )
    return ok, f"ok_cwx_499={ok499}, ok_cwx_500={ok500}"


def t2_f17_04(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f17_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_1.wav", ec.build_pcm_wav(5.0))
    ec.PROBES.get_player_m4_probe()
    evs = _press_seq("ENTER", 2300) + _press_seq("ENTER", 2500) + _hold_seq("ENTER", 2700, 650) + ["snap:after@3450"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3600, san=True)
    s = sim["snaps"][0]
    ok = s["scr"] == 4 and s["pstate"] == 1 and s["player_hide_cwx"] == 0 and s["is_tr_screen"] == 0
    return ok, f"scr={s['scr']}, pstate={s['pstate']}, hide={s['player_hide_cwx']}, tr={s['is_tr_screen']}"


def t2_f17_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f17_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_1.wav", ec.build_pcm_wav(1.0))
    b.write_bytes("/record", "REC_1.cwx", ec.build_cwx1([(0, 800, 0, 1, "end")], duration_ms=1000))
    ec.PROBES.get_player_m4_probe()
    evs = _press_seq("ENTER", 2300) + _press_seq("ENTER", 2500) + ["snap:end_before@3850"] + _hold_seq("ENTER", 4000, 550) + ["snap:end_tog@4650"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=4800, san=True)
    if len(sim["snaps"]) != 2:
        return False, f"expected 2 snaps, got {len(sim['snaps'])}"
    s_before, s_after = sim["snaps"]
    ok = (
        s_before["scr"] == 4 and s_before["pstate"] == 2 and s_before["player_hide_cwx"] == 0 and s_before["is_tr_screen"] == 1
        and s_after["scr"] == 4 and s_after["pstate"] == 2 and s_after["player_hide_cwx"] == 1 and s_after["is_tr_screen"] == 0
    )
    return ok, f"before={s_before}, after={s_after}"


# =============================================================================
# Feature #18 Boundaries
# =============================================================================

def t2_f18_01(w: Path) -> Tuple[bool, str]:
    sd_dir = ec.REPO_ROOT / "sdcard"
    if not sd_dir.is_dir():
        return False, "sdcard/ missing"
    all_files = sorted(str(p.relative_to(sd_dir)) for p in sd_dir.rglob("*") if p.is_file())
    bad = [f for f in all_files if not f.endswith("README.html")]
    return len(all_files) == 6 and len(bad) == 0, f"files={all_files}, non_html={bad}"


def t2_f18_02(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f18_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks", "readme.HTML", b"<html></html>")
    b.write_bytes("/music", "Readme.Html", b"<html></html>")
    sim = ec.run_fw_sim(img, end_ms=2500)
    ok = sim["books_count"] == 0 and sim["music_count"] == 0
    return ok, f"books={sim['books_count']}, music={sim['music_count']}"


def t2_f18_03(w: Path) -> Tuple[bool, str]:
    sd_dir = ec.REPO_ROOT / "sdcard"
    htmls = list(sd_dir.rglob("README.html"))
    if len(htmls) != 6:
        return False, f"expected 6 README.html, found {len(htmls)}"
    for p in htmls:
        txt = p.read_text(encoding="utf-8", errors="replace").lower()
        if "http://" in txt or "https://" in txt:
            if "<script" in txt or "<img" in txt or "<link" in txt:
                return False, f"external resource tag in {p}"
    return True, "All 6 README.html files are offline self-contained"


def t2_f18_04(w: Path) -> Tuple[bool, str]:
    prov = ec.REPO_ROOT / "tools" / "sd_provision.py"
    if not prov.is_file():
        return False, f"missing {prov}"
    mnt = w / "mnt"
    (mnt / "record").mkdir(parents=True)
    (mnt / "cassini").mkdir(parents=True)
    (mnt / "record" / "REC_0001.wav").write_bytes(b"RIFF_EXISTING")
    (mnt / "cassini" / "settings.bin").write_bytes(b"SETTINGS_BIN")
    subprocess.run(["python3", str(prov), "--mount", str(mnt)], check=True, stdout=subprocess.PIPE, timeout=60.0)
    subprocess.run(["python3", str(prov), "--mount", str(mnt)], check=True, stdout=subprocess.PIPE, timeout=60.0)
    ok = (
        (mnt / "record" / "REC_0001.wav").read_bytes() == b"RIFF_EXISTING"
        and (mnt / "cassini" / "settings.bin").read_bytes() == b"SETTINGS_BIN"
        and (mnt / "README.html").is_file()
    )
    return ok, "Idempotent provisioning preserved existing recordings & settings"


def t2_f18_05(w: Path) -> Tuple[bool, str]:
    img = w / "t2_f18_05.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/Book", "._README.html", b"appledouble")
    b.write_bytes("/audiobooks/Author/Book", ".DS_Store", b"ds")
    b.write_bytes("/record", "._REC_0001.wav", b"appledouble")
    sim = ec.run_fw_sim(img, end_ms=2500)
    ok = sim["books_count"] == 0 and sim["rec_count"] == 0
    return ok, f"books={sim['books_count']}, rec={sim['rec_count']}"


# =============================================================================
# Feature #19 Boundaries
# =============================================================================

def _require_media_tool() -> Path:
    p = ec.REPO_ROOT / "tools" / "media_to_device.py"
    if not p.is_file():
        raise FileNotFoundError(f"missing {p}")
    return p


def t2_f19_01(w: Path) -> Tuple[bool, str]:
    tool = _require_media_tool()
    src = w / "src_63"
    src.mkdir(parents=True, exist_ok=True)
    (src / ("a" * 58 + "äöü.wav")).write_bytes(ec.build_pcm_wav(1.0))
    dest = w / "dest_63"
    subprocess.run(
        ["python3", str(tool), str(src), "--dest", str(dest), "--type", "books", "--author", "A", "--book", "B"],
        check=True, stdout=subprocess.PIPE, timeout=60.0,
    )
    wavs = list((dest / "audiobooks").rglob("*.wav"))
    if not wavs:
        return False, "no wav emitted"
    fn = wavs[0].name
    raw = fn.encode("utf-8")
    ok = len(raw) <= 63 and fn.endswith(".wav")
    return ok, f"len={len(raw)}, fn={fn!r}"


def t2_f19_02(w: Path) -> Tuple[bool, str]:
    tool = _require_media_tool()
    src = w / "src_159"
    src.mkdir(parents=True, exist_ok=True)
    (src / ("Track_" * 8 + ".wav")).write_bytes(ec.build_pcm_wav(1.0))
    dest = w / "dest_159"
    res = subprocess.run(
        ["python3", str(tool), str(src), "--dest", str(dest), "--type", "books", "--author", "A" * 70, "--book", "B" * 70],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0,
    )
    if res.returncode != 0:
        return False, f"expected clean clamping of long author/book, failed ({res.returncode}): {res.stderr.strip()}"
    wavs = list((dest / "audiobooks").rglob("*.wav"))
    if not wavs:
        return False, "no wav generated under clamped path"
    rel = "/" + str(wavs[0].relative_to(dest))
    fn_ok = len(wavs[0].name.encode("utf-8")) <= 63
    rel_ok = len(rel.encode("utf-8")) <= 159
    # Verify invalid --rate 12345 is rejected cleanly (non-zero, no Python Traceback)
    bad = subprocess.run(
        ["python3", str(tool), str(src), "--dest", str(w / "dest_bad"), "--type", "books", "--author", "A", "--book", "B", "--rate", "12345"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0,
    )
    bad_ok = bad.returncode != 0 and "Traceback" not in bad.stderr and "Invalid --rate 12345" in bad.stderr
    ok = fn_ok and rel_ok and bad_ok
    return ok, f"rel_len={len(rel.encode('utf-8'))}, fn_len={len(wavs[0].name.encode('utf-8'))}, bad_rc={bad.returncode}"


def t2_f19_03(w: Path) -> Tuple[bool, str]:
    tool = _require_media_tool()
    src105 = w / "src_105"
    src105.mkdir(parents=True, exist_ok=True)
    wav = ec.build_pcm_wav(0.2)
    for i in range(1, 106):
        (src105 / f"track_{i:03d}.wav").write_bytes(wav)
    dest105 = w / "dest_105"
    subprocess.run(
        ["python3", str(tool), str(src105), "--dest", str(dest105), "--type", "books", "--author", "A", "--book", "B105"],
        check=True, stdout=subprocess.PIPE, timeout=60.0,
    )
    names105 = sorted(p.name for p in (dest105 / "audiobooks" / "A" / "B105").glob("*.wav"))
    ok = len(names105) == 105 and names105[0].startswith("001") and names105[-1].startswith("105")
    return ok, f"first={names105[0] if names105 else None}, last={names105[-1] if names105 else None}"


def t2_f19_04(w: Path) -> Tuple[bool, str]:
    tool = _require_media_tool()
    src = w / "src_san"
    src.mkdir(parents=True, exist_ok=True)
    (src / "01_Test.wav").write_bytes(ec.build_pcm_wav(0.5))
    dest = w / "dest_san"
    subprocess.run(
        ["python3", str(tool), str(src), "--dest", str(dest), "--type", "books", "--author", "Au:th*or?", "--book", "Bo<ok>|\"1"],
        check=True, stdout=subprocess.PIPE, timeout=60.0,
    )
    wavs = list((dest / "audiobooks").rglob("*.wav"))
    if not wavs:
        return False, "no output wav"
    rel = str(wavs[0].relative_to(dest / "audiobooks"))
    bad_chars = set(':*?"<>|')
    ok = not any(c in bad_chars for c in rel)
    return ok, f"rel={rel!r}"


def t2_f19_05(w: Path) -> Tuple[bool, str]:
    # Verify BootROM PID guard across tools/*.py
    for name in ("usb_sync.py", "dev_cycle.py", "flash_ranges.py", "openfw_usb.py"):
        p = ec.REPO_ROOT / "tools" / name
        if not p.is_file():
            return False, f"missing {p}"
    res = subprocess.run(
        ["python3", str(ec.REPO_ROOT / "tools" / "test_tools.py")],
        cwd=str(ec.REPO_ROOT), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=120.0,
    )
    return res.returncode == 0, f"test_tools rc={res.returncode}"


TIER2_CASES: List[Tuple[str, str, Callable[[Path], Tuple[bool, str]]]] = [
    ("T2-F01-01", "F01", t2_f01_01), ("T2-F01-02", "F01", t2_f01_02), ("T2-F01-03", "F01", t2_f01_03), ("T2-F01-04", "F01", t2_f01_04), ("T2-F01-05", "F01", t2_f01_05),
    ("T2-F02-01", "F02", t2_f02_01), ("T2-F02-02", "F02", t2_f02_02), ("T2-F02-03", "F02", t2_f02_03), ("T2-F02-04", "F02", t2_f02_04), ("T2-F02-05", "F02", t2_f02_05),
    ("T2-F03-01", "F03", t2_f03_01), ("T2-F03-02", "F03", t2_f03_02), ("T2-F03-03", "F03", t2_f03_03), ("T2-F03-04", "F03", t2_f03_04), ("T2-F03-05", "F03", t2_f03_05),
    ("T2-F04-01", "F04", t2_f04_01), ("T2-F04-02", "F04", t2_f04_02), ("T2-F04-03", "F04", t2_f04_03), ("T2-F04-04", "F04", t2_f04_04), ("T2-F04-05", "F04", t2_f04_05),
    ("T2-F05-01", "F05", t2_f05_01), ("T2-F05-02", "F05", t2_f05_02), ("T2-F05-03", "F05", t2_f05_03), ("T2-F05-04", "F05", t2_f05_04), ("T2-F05-05", "F05", t2_f05_05),
    ("T2-F06-01", "F06", t2_f06_01), ("T2-F06-02", "F06", t2_f06_02), ("T2-F06-03", "F06", t2_f06_03), ("T2-F06-04", "F06", t2_f06_04), ("T2-F06-05", "F06", t2_f06_05),
    ("T2-F07-01", "F07", t2_f07_01), ("T2-F07-02", "F07", t2_f07_02), ("T2-F07-03", "F07", t2_f07_03), ("T2-F07-04", "F07", t2_f07_04), ("T2-F07-05", "F07", t2_f07_05),
    ("T2-F08-01", "F08", t2_f08_01), ("T2-F08-02", "F08", t2_f08_02), ("T2-F08-03", "F08", t2_f08_03), ("T2-F08-04", "F08", t2_f08_04), ("T2-F08-05", "F08", t2_f08_05),
    ("T2-F09-01", "F09", t2_f09_01), ("T2-F09-02", "F09", t2_f09_02), ("T2-F09-03", "F09", t2_f09_03), ("T2-F09-04", "F09", t2_f09_04), ("T2-F09-05", "F09", t2_f09_05),
    ("T2-F10-01", "F10", t2_f10_01), ("T2-F10-02", "F10", t2_f10_02), ("T2-F10-03", "F10", t2_f10_03), ("T2-F10-04", "F10", t2_f10_04), ("T2-F10-05", "F10", t2_f10_05),
    ("T2-F11-01", "F11", t2_f11_01), ("T2-F11-02", "F11", t2_f11_02), ("T2-F11-03", "F11", t2_f11_03), ("T2-F11-04", "F11", t2_f11_04), ("T2-F11-05", "F11", t2_f11_05),
    ("T2-F12-01", "F12", t2_f12_01), ("T2-F12-02", "F12", t2_f12_02), ("T2-F12-03", "F12", t2_f12_03), ("T2-F12-04", "F12", t2_f12_04), ("T2-F12-05", "F12", t2_f12_05),
    ("T2-F13-01", "F13", t2_f13_01), ("T2-F13-02", "F13", t2_f13_02), ("T2-F13-03", "F13", t2_f13_03), ("T2-F13-04", "F13", t2_f13_04), ("T2-F13-05", "F13", t2_f13_05),
    ("T2-F14-01", "F14", t2_f14_01), ("T2-F14-02", "F14", t2_f14_02), ("T2-F14-03", "F14", t2_f14_03), ("T2-F14-04", "F14", t2_f14_04), ("T2-F14-05", "F14", t2_f14_05),
    ("T2-F15-01", "F15", t2_f15_01), ("T2-F15-02", "F15", t2_f15_02), ("T2-F15-03", "F15", t2_f15_03), ("T2-F15-04", "F15", t2_f15_04), ("T2-F15-05", "F15", t2_f15_05),
    ("T2-F16-01", "F16", t2_f16_01), ("T2-F16-02", "F16", t2_f16_02), ("T2-F16-03", "F16", t2_f16_03), ("T2-F16-04", "F16", t2_f16_04), ("T2-F16-05", "F16", t2_f16_05),
    ("T2-F17-01", "F17", t2_f17_01), ("T2-F17-02", "F17", t2_f17_02), ("T2-F17-03", "F17", t2_f17_03), ("T2-F17-04", "F17", t2_f17_04), ("T2-F17-05", "F17", t2_f17_05),
    ("T2-F18-01", "F18", t2_f18_01), ("T2-F18-02", "F18", t2_f18_02), ("T2-F18-03", "F18", t2_f18_03), ("T2-F18-04", "F18", t2_f18_04), ("T2-F18-05", "F18", t2_f18_05),
    ("T2-F19-01", "F19", t2_f19_01), ("T2-F19-02", "F19", t2_f19_02), ("T2-F19-03", "F19", t2_f19_03), ("T2-F19-04", "F19", t2_f19_04), ("T2-F19-05", "F19", t2_f19_05),
]
