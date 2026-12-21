#!/usr/bin/env python3
"""
Tier 3 — Cross-Feature Pairwise Integration Scenarios (23 cases: T3-01 .. T3-23).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

from pathlib import Path
import shutil
import struct
import subprocess
import sys
from typing import Callable, List, Tuple

import e2e_common as ec


def _dos_ts(year: int, month: int, day: int, hour: int = 12, minute: int = 0, sec: int = 0) -> int:
    return (((year - 1980) << 9) | (month << 5) | day) << 16 | ((hour << 11) | (minute << 5) | (sec // 2))


def _press_seq(key: str, start_ms: int, dur_ms: int = 60) -> List[str]:
    return [f"key:{key}@{start_ms}", f"key:NONE@{start_ms + dur_ms}"]


def _hold_seq(key: str, start_ms: int, dur_ms: int) -> List[str]:
    return [f"key:{key}@{start_ms}", f"key:NONE@{start_ms + dur_ms}"]


def _require_media_tool() -> Path:
    p = ec.REPO_ROOT / "tools" / "media_to_device.py"
    if not p.is_file():
        raise FileNotFoundError(f"missing {p}")
    return p


def _populate_from_dir(builder: ec.ExfatImageBuilder, root_dir: Path) -> None:
    for p in sorted(root_dir.rglob("*")):
        if p.is_file():
            rel_parent = "/" + str(p.parent.relative_to(root_dir)).replace("\\", "/")
            if rel_parent == "/.":
                rel_parent = "/"
            builder.write_bytes(rel_parent, p.name, p.read_bytes())


def t3_01(w: Path) -> Tuple[bool, str]:
    """#19 + #1 + #7 + #10: media_to_device Čapek/Válka s mloky 12 chapters -> exFAT -> fsck -> scan + nat sort."""
    tool = _require_media_tool()
    src = w / "src"
    src.mkdir(parents=True)
    wav = ec.build_pcm_wav(1.0)
    for i in range(1, 13):
        (src / f"{i}_Kapitola_{i}.wav").write_bytes(wav)
    dest = w / "sd"
    subprocess.run(
        ["python3", str(tool), str(src), "--dest", str(dest), "--type", "books", "--author", "Čapek", "--book", "Válka s mloky"],
        check=True, stdout=subprocess.PIPE, timeout=60.0,
    )
    img = w / "t3_01.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    _populate_from_dir(b, dest)
    rc_f, _, err_f = ec.fsck_exfat(img)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2700) + ["snap:ch@2950"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3100)
    fns = [f["fn"] for f in sim["files"]]
    ok = rc_f == 0 and sim["books_count"] == 1 and len(fns) == 12 and fns[0].startswith("01") and fns[-1].startswith("12")
    return ok, f"fsck={rc_f} {err_f}, books={sim['books_count']}, fns={fns[:2]}..{fns[-1:]}"


def t3_02(w: Path) -> Tuple[bool, str]:
    """#3 + #4 + #15: ch1 done, ch2 at 15:28/37:45, ch3 unstarted."""
    img = w / "t3_02.img"
    b = ec.ExfatImageBuilder(img, size_mb=32)
    # Use 2265s? Use 1s wavs or 2265s ADPCM (IMA-ADPCM 2265s is ~18 MB -> use 16kHz ADPCM 60s or 2265s in 64MB image)
    # 2265s at 16kHz IMA-ADPCM = ~18.1 MB -> 32MB image fits cleanly
    wav1 = ec.build_ima_adpcm_wav(10.0)
    wav2 = ec.build_ima_adpcm_wav(2265.0)
    b.write_bytes("/audiobooks/Stevenson/Jekyll", "01.wav", wav1)
    b.write_bytes("/audiobooks/Stevenson/Jekyll", "02.wav", wav2)
    b.write_bytes("/audiobooks/Stevenson/Jekyll", "03.wav", wav1)
    ap = ec.PROBES.get_apmem_probe()
    ec.run_json_cmd([str(ap), "save_load_pos", str(img), "/audiobooks/Stevenson/Jekyll", "01.wav", str(len(wav1)), str(ec.APMEM_POS_DONE)])
    ec.run_json_cmd([str(ap), "save_load_pos", str(img), "/audiobooks/Stevenson/Jekyll", "02.wav", str(len(wav2)), "928"])
    ec.run_json_cmd([str(ap), "save_summary", str(img), "/audiobooks/Stevenson/Jekyll", "3", "1", "2"])
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + ["snap:root@2700"] + _press_seq("ENTER", 2850) + ["snap:ch@3050"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3200)
    s_root, s_ch = sim["snaps"]
    ok = "ch 2 of 3" in s_root["footer"].lower() and s_ch["sel"] == 1 and "15:28" in s_ch["footer"]
    return ok, f"root_foot={s_root['footer']!r}, ch_sel={s_ch['sel']}, ch_foot={s_ch['footer']!r}"


def t3_03(w: Path) -> Tuple[bool, str]:
    """#5 + #14 + #4: OFL2 v2 with Books, Music, Files -> unified fw_sim (BT=0 and BT=1) Home 6 tiles & detail lines."""
    img = w / "t3_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(2.0)
    b.write_bytes("/record", "Memo_01.wav", wav)
    for ch in range(1, 5):
        b.write_bytes("/audiobooks/Verne/Nautilus", f"{ch:02d}.wav", wav)
    for trk in range(1, 4):
        b.write_bytes("/music/Group/LiveSetOne", f"{trk:02d}.wav", wav)
    ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "save_summary", str(img), "/audiobooks/Verne/Nautilus", "10", "2", "3"])
    ofl2 = ec.build_ofl2(
        1,
        [
            ("/record", "Memo_01.wav", 1, 0, 1, 1, 0),
            ("/audiobooks/Verne/Nautilus", "03.wav", 1, 3, 10, 1, 0),
            ("/music/Group/LiveSetOne", "02.wav", 0, 2, 3, 1, 0),
        ],
    )
    b.write_bytes("/cassini", "last_loc.bin", ofl2)
    ec.PROBES.get_m2_struct_probe()
    results = []
    for bt_flag in (False, True):
        sim = ec.run_fw_sim(img, events=["snap:home@2300"], end_ms=2450, bt=bt_flag)
        s = sim["snaps"][0]
        d1_all = s.get("home_d1", [])
        files_d = d1_all[1] if len(d1_all) > 1 else ""
        books_d = d1_all[2] if len(d1_all) > 2 else ""
        music_d = d1_all[3] if len(d1_all) > 3 else ""
        ok_run = (
            s["scr"] == 0
            and s["vis_n"] == 6
            and s["has_last"] == 1
            and "1 recording" in files_d.lower()
            and "Nautilus" in books_d
            and "ch 3 of 10" in books_d.lower()
            and "LiveSetOne" in music_d
            and "2 of 3" in music_d
        )
        results.append((bt_flag, ok_run, s["vis_n"], books_d, music_d))
        if not ok_run:
            return False, f"bt={bt_flag} failed: d1={d1_all}, snap={s}"
    return True, f"bt0_and_bt1={results}"


def t3_04(w: Path) -> Tuple[bool, str]:
    """#5 + #8 + #14: OFL1 v1 migration pointing to /audiobooks/FlatBook/01.wav (Other fallback) -> 5 tiles + framed."""
    img = w / "t3_04.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/FlatBook", "01.wav", ec.build_pcm_wav(2.0))
    b.write_bytes("/cassini", "last_loc.bin", ec.build_ofl1(1, 30, "01.wav", "/audiobooks/FlatBook"))
    ec.PROBES.get_m2_struct_probe()
    evs = ["snap:home@2300"] + _press_seq("RIGHT", 2400) + _press_seq("ENTER", 2600) + ["snap:books@2730"] + _press_seq("ENTER", 2750) + ["snap:flat@2900"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=2950)
    sh, sb, flat = sim["snaps"]
    ok = sh["vis_n"] == 5 and "other" in sb["rows"][0]["n"].lower() and "FlatBook" in flat["rows"][0]["n"]
    return ok, f"home_vis={sh['vis_n']}, books_rows={sb['rows']}"


def t3_05(w: Path) -> Tuple[bool, str]:
    """#9 + #2 + #12: /record/R1, /record-ns/N1, /cassini/C1 -> Files [N1, R1], Hold OK deletes N1."""
    img = w / "t3_05.img"
    out_img = w / "t3_05_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/record", "R1.wav", wav, _dos_ts(2026, 11, 10))
    b.write_bytes("/record-ns", "N1.wav", wav, _dos_ts(2026, 11, 12))
    b.write_bytes("/record-ns", "N1.cwx", ec.build_cwx1([(0, 400, 0, 1, "hi")]), _dos_ts(2026, 11, 12))
    b.write_bytes("/cassini", "C1.wav", wav, _dos_ts(2026, 11, 15))
    evs = (
        _press_seq("ENTER", 2300) + ["snap:list@2550"]
        + _hold_seq("ENTER", 2700, 700) + ["snap:del_q@3500"]
        + _hold_seq("ENTER", 3650, 1350) + ["snap:after@5150"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=5250, out_img=out_img)
    s_list, s_del, s_after = sim["snaps"]
    fns_after = [f["fn"] for f in sim["files"]]
    p_ex = ec.PROBES.get_exfat_probe()
    f_ns = ec.run_json_cmd([str(p_ex), "find", str(out_img), "/record-ns/N1.wav"])
    ok = s_list["fc"] == 2 and s_del["scr"] == 5 and s_after["fc"] == 1 and fns_after == ["R1.wav"] and f_ns.get("rc") != 0
    return ok, f"list_fc={s_list['fc']}, del_scr={s_del['scr']}, after={fns_after}"


def t3_06(w: Path) -> Tuple[bool, str]:
    """#9 + #14 + #19: +XREC LS/PUT REC with /record (2) + /record-ns (3) -> unsynced=2."""
    img = w / "t3_06.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/record", "REC_0001.wav", wav)
    b.write_bytes("/record", "REC_0002.wav", wav)
    for i in range(1, 4):
        b.write_bytes("/record-ns", f"N{i}.wav", wav)
    xr = ec.run_json_cmd([str(ec.PROBES.get_xrec_probe()), "ls_and_put", str(img), "N1.cwx"])
    ui = ec.run_json_cmd([str(ec.PROBES.get_ui_probe(1)), "home", "1", "0", "0", "3", "0", "0", "0", "0", "0", "2", "1"])
    t_sync = ui["tiles"][3]
    txt_sync = (t_sync["d0"] + " " + t_sync["d1"]).lower()
    ok = (
        "REC_0001.wav" in xr["ls"] and "N1.wav" not in xr["ls"]
        and "ERR,NOENT" in xr["put_reply"]
        and "2 unsynced" in txt_sync
        and ec.UI_COL_AMBER in (t_sync["d0_col"], t_sync["d1_col"])
    )
    return ok, f"ls={xr['ls']!r}, put={xr['put_reply']!r}, sync={t_sync}"


def t3_07(w: Path) -> Tuple[bool, str]:
    """#11 + #17 + #16: Shuffle all -> advance 3 -> pos>=3s PREV restarts -> PREV <3s returns to track 2."""
    img = w / "t3_07.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(6.0)
    for i in range(1, 11):
        b.write_bytes(f"/music/Art{(i%2)+1}/Alb{(i%2)+1}", f"{i:02d}_Song{i}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2700)
        + _press_seq("RIGHT", 2900, 60)
        + _press_seq("RIGHT", 3100, 60) + ["snap:t2@3260"]
        + _press_seq("RIGHT", 3350, 60) + ["snap:t3@3510"]
        + _press_seq("LEFT", 6800, 60) + ["snap:rst@6950"]
        + _press_seq("LEFT", 7100, 60) + ["snap:prev@7260"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=7400)
    sn = {s["tag"]: s for s in sim["snaps"]}
    ok = (
        len(sim["snaps"]) == 4
        and all(sn[k]["scr"] == 4 and len(sn[k]["player_date"]) > 0 for k in ("t2", "t3", "rst", "prev"))
        and sn["t3"]["player_date"] != sn["t2"]["player_date"]
        and "\ue005" in sn["t3"]["play_bar_l"]
        and sn["rst"]["player_date"] == sn["t3"]["player_date"]
        and sn["rst"]["pos"] <= 1
        and sn["prev"]["player_date"] == sn["t2"]["player_date"]
    )
    return ok, f"t2={sn['t2']['player_date']}, t3={sn['t3']['player_date']}, rst={sn['rst']['player_date']}@{sn['rst']['pos']}, prev={sn['prev']['player_date']}"


def t3_08(w: Path) -> Tuple[bool, str]:
    """#11 + #5 + #15: Shuffle retains its playhead and speed-dial controls across a reboot."""
    img = w / "t3_08.img"
    out_img = w / "t3_08_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(32.0)
    for i in range(1, 6):
        b.write_bytes("/music/Art/Alb", f"{i:02d}_T{i}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2750)
    evs += _press_seq("RIGHT", 3200, 480) + ["snap:fwd@3800"] + _press_seq("ENTER", 3950)
    evs += _press_seq("LEFT", 5300, 480) + ["snap:rev@5920"] + _press_seq("ENTER", 6000)
    evs += _press_seq("BACK", 7400)
    run = ec.run_fw_sim(img, events=evs, end_ms=7700, out_img=out_img)
    ec.run_json_cmd([str(ec.PROBES.get_exfat_probe()), "read", str(out_img), "/cassini/last_loc.bin", str(w / "loc.bin")], check=False)
    raw = (w / "loc.bin").read_bytes() if (w / "loc.bin").exists() else b""
    parsed = ec.parse_ofl2(raw) if len(raw) == 720 else {}
    music = parsed["libs"][2]
    cold = ec.run_fw_sim(out_img, events=_press_seq("LEFT", 2300) + _press_seq("ENTER", 2500)
                         + ["snap:resume@2800"], end_ms=3000)["snaps"][0]
    fwd, rev = run["snaps"]
    ok = (music["shuffle"] == 1 and music["resume_sec"] >= 2 and fwd["pscrub"] == 2
          and rev["pscrub"] == -1 and cold["scr"] == 4 and cold["pos"] == music["resume_sec"]
          and cold["player_date"] == fwd["player_date"])
    return ok, f"music={music}, dial={fwd['pscrub']}/{rev['pscrub']}, cold={cold['scr']}/{cold['pos']}"


def t3_09(w: Path) -> Tuple[bool, str]:
    """#17 + #16 + #19: Converted book + .cwx -> Hold OK 500ms toggles cwx <-> std without pausing."""
    img = w / "t3_09.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Author/Book", "01.wav", ec.build_pcm_wav(5.0))
    b.write_bytes("/audiobooks/Author/Book", "01.cwx", ec.build_cwx1([(0, 1000, 0, 1, "Chapter"), (1000, 2000, 0, 0, "One")], duration_ms=5000))
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _press_seq("ENTER", 2900)
        + ["snap:cwx1@3100"]
        + _hold_seq("ENTER", 3200, 550) + ["snap:std@3850"]
        + _hold_seq("ENTER", 4000, 550) + ["snap:cwx2@4650"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=4800)
    s0, s1, s2 = sim["snaps"]
    ok = (
        all(s["scr"] == 4 and s["pstate"] == 0 for s in (s0, s1, s2))
        and s0["player_hide_cwx"] == 0 and s1["player_hide_cwx"] == 1 and s2["player_hide_cwx"] == 0
        and s0["is_tr_screen"] == 1 and s1["is_tr_screen"] == 0 and s2["is_tr_screen"] == 1
        and "Book" in s1["play_bar_l"]
    )
    return ok, f"snaps={[ (s['scr'], s['pstate'], s['player_hide_cwx'], s['is_tr_screen'], s['play_bar_l']) for s in sim['snaps'] ]}"


def t3_10(w: Path) -> Tuple[bool, str]:
    """#12 + #6 + #15: 135-chapter War and Peace -> VOL- 3x -> hold NEXT -> 80ms idle WAV read + LBA cls + status bar."""
    img = w / "t3_10.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav = ec.build_pcm_wav(1.0)
    for i in range(1, 136):
        b.write_bytes("/audiobooks/Tolstoy/War and Peace", f"{i:03d}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700)
        + _press_seq("VOL_DOWN", 2900) + _press_seq("VOL_DOWN", 3050) + _press_seq("VOL_DOWN", 3200)
        + ["snap:v15@3350", "key:RIGHT@3450", "mark_reads:r0@3900", "key:NONE@4300", "mark_reads:r1@4310", "mark_reads:r2@4450", "snap:done@4460"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=4550)
    marks = {m["tag"]: m for m in sim["marks"]}
    s0, s1 = sim["snaps"]
    cls_idle = {k: marks["r2"]["cls"][k] - marks["r1"]["cls"][k] for k in marks["r1"]["cls"]}
    ok = (
        s0["sel"] == 15
        and (marks["r1"]["reads"] - marks["r0"]["reads"]) == 0
        and (marks["r2"]["reads"] - marks["r1"]["reads"]) > 0
        and cls_idle.get("wav_hdr") == 1
        and cls_idle.get("wav_data") == 0
        and s1["fc"] == 135
    )
    return ok, f"s0_sel={s0['sel']}, cls_idle={cls_idle}, r0={marks['r0']['reads']}, r1={marks['r1']['reads']}, r2={marks['r2']['reads']}"


def t3_11(w: Path) -> Tuple[bool, str]:
    """#12 + #15 + #7: Books root 4 authors -> VOL-/VOL+ steps cleanly through all groups preserving scroll."""
    img = w / "t3_11.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for au, bk in [("Austen", "Emma"), ("Melville", "Moby Dick"), ("Stevenson", "Jekyll")]:
        b.write_bytes(f"/audiobooks/{au}/{bk}", "01.wav", wav)
    b.write_bytes("/audiobooks/Pinocchio", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:g0@2650"]
        + _press_seq("VOL_DOWN", 2750) + ["snap:g1@2900"]
        + _press_seq("VOL_DOWN", 3000) + ["snap:g2@3150"]
        + _press_seq("VOL_DOWN", 3250) + ["snap:g3@3400"]
        + _press_seq("VOL_UP", 3500) + ["snap:b2@3650"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3750)
    sels = [s["sel"] for s in sim["snaps"]]
    scrolls = [s["scroll"] for s in sim["snaps"]]
    ok = sels == [0, 1, 2, 3, 2] and scrolls == [0, 0, 0, 1, 1]
    return ok, f"sels={sels}, scrolls={scrolls}"


def t3_12(w: Path) -> Tuple[bool, str]:
    """#14 + #7 + #8: sd_ok=0 (4 tiles) -> insert card with sdcard/ + 1 music track -> 5 tiles."""
    img = w / "t3_12.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks", "README.html", b"<html></html>")
    b.write_bytes("/music/Art/Alb", "01.wav", ec.build_pcm_wav(1.0))
    ec.PROBES.get_m2_struct_probe()
    sim_nosd = ec.run_fw_sim(None, events=["snap:nosd@2300"], end_ms=2450, no_sd=True)
    s_nosd = sim_nosd["snaps"][0]
    sim = ec.run_fw_sim(img, events=["sd:0@0", "snap:nosd@2300", "sd:1@2500", "snap:mounted@13000"], end_ms=13200)
    s0, s1 = sim["snaps"]
    ok = (
        s_nosd["sd_ok"] == 0 and s_nosd["vis_n"] == 4
        and s0["sd_ok"] == 0 and s0["vis_n"] == 4
        and s1["sd_ok"] == 1 and s1["vis_n"] == 5 and s1["books"] == 0 and s1["music"] >= 1
    )
    return ok, f"nosd={(s_nosd['sd_ok'],s_nosd['vis_n'])}, s0={(s0['sd_ok'],s0['vis_n'])}, s1={(s1['sd_ok'],s1['vis_n'],s1['books'],s1['music'])}"


def t3_13(w: Path) -> Tuple[bool, str]:
    """#1 + #13 + #15: Cyrillic /music/Хор/Новый альбом/01_Пьеса.wav + UI_LANG_RU via unified fw_sim."""
    img = w / "t3_13.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/music/Хор/Новый альбом", "01_Пьеса.wav", ec.build_pcm_wav(1.0))
    ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "save_settings_and_loc", str(img), "17"])
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300)
        + _press_seq("ENTER", 2500)
        + ["snap:mroot@2700"]
        + _press_seq("RIGHT", 2750)
        + _press_seq("ENTER", 2950)
        + ["snap:malb@3180"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3300)
    s_root, s_alb = sim["snaps"]
    bar_l_end = s_alb["bar_l_x"] + min(s_alb["bar_l_w"], s_alb["bar_l_obj_w"])
    root_rows = [r["n"].lower() for r in s_root["rows"]]
    alb_rows = [r["n"] for r in s_alb["rows"]]
    ok = (
        s_root["scr"] == 3
        and s_alb["scr"] == 3
        and any("хор" in rn for rn in root_rows)
        and any("Пьеса" in rn for rn in alb_rows)
        and s_alb["foot_w"] <= 154
        and ("\u25b6" in s_alb["footer"] or "Пуск" in s_alb["footer"])
        and bar_l_end <= s_alb["sub_x"]
    )
    return ok, f"root_rows={s_root['rows']}, alb_rows={s_alb['rows']}, footer={s_alb['footer']!r}, foot_w={s_alb['foot_w']}, bar_l_end={bar_l_end}, sub_x={s_alb['sub_x']}"


def t3_14(w: Path) -> Tuple[bool, str]:
    """#15 + #16 + #13: DE/FR/RU 135-chapter >1h chapter -> statusMaxX + compact footer + UTF-8 truncation + boundary."""
    p = ec.PROBES.get_ui_probe(1)
    aud = ec.run_json_cmd([str(p), "i18n_audit"])
    if aud["empty"] != 0 or aud["missing_sm"] != 0 or aud["missing_md"] != 0:
        return False, f"i18n_audit failed: {aud}"
    for lang in (2, 4, 17):
        r = ec.run_json_cmd([str(p), "files_render", str(lang), "0"])
        bar_l_end = r["bar_l_x"] + min(r["bar_l_w"], r["bar_l_obj_w"])
        right_lim = min(r["clk_x"], r["hp_x"]) if r["hp_x"] > 0 else r["clk_x"]
        clk_hp_ok = (r["hp_x"] == 0) or ((r["clk_x"] + r["clk_tw"]) <= r["hp_x"]) or ((r["hp_x"] + r["hp_w"]) <= r["clk_x"])
        foot_ok = (r["foot_w"] <= 154) and (lang not in (2, 17) or "\u25b6" in r["foot"]) and (r["raw_foot_w"] <= 152 or "\u25b6" in r["foot"])
        if not foot_ok or bar_l_end > r["sub_x"] or (r["sub_x"] + r["sub_w"]) > right_lim or not clk_hp_ok:
            return False, f"lang={lang} failed: {r}"
    # Verify multi-byte UTF-8 bar_l truncation (RU) + exact 152 vs 153 px boundary
    ru_title = "\u0412\u043e\u0439\u043d\u0430 \u0438 \u043c\u0438\u0440 \u2014 \u041b\u0435\u0432 \u0422\u043e\u043b\u0441\u0442\u043e\u0439"
    r_ru = ec.run_json_cmd([str(p), "files_render", "17", "0", "135", "0", "0", ru_title])
    ru_end = r_ru["bar_l_x"] + min(r_ru["bar_l_w"], r_ru["bar_l_obj_w"])
    if "\ufffd" in r_ru["bar_l"] or not (r_ru["bar_l"].endswith("...") or "\u2026" in r_ru["bar_l"]) or ru_end > r_ru["sub_x"]:
        return False, f"RU UTF-8 bar_l truncation failed: {r_ru}"
    bnd = ec.run_json_cmd([str(p), "footer_boundary"])
    if bnd["w152"]["raw_foot_w"] != 152 or "\u25b6" in bnd["w152"]["foot"] or bnd["w153"]["raw_foot_w"] != 153 or "\u25b6" not in bnd["w153"]["foot"]:
        return False, f"footer_boundary failed: {bnd}"
    return True, "DE/FR/RU statusMaxX + compact ▶ footer + UTF-8 truncation + 152/153 boundary + 100% glyphs verified"


def t3_15(w: Path) -> Tuple[bool, str]:
    """#6 + #18 + #19: sdcard/ + 160-file album -> fsck -> 160 tracks loaded, README ignored."""
    img = w / "t3_15.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    b.write_bytes("/music", "README.html", b"<html></html>")
    wav = ec.build_pcm_wav(0.5)
    for i in range(1, 161):
        b.write_bytes("/music/Art/Alb160", f"{i:03d}.wav", wav)
    rc_f, _, _ = ec.fsck_exfat(img)
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("RIGHT", 2700) + _press_seq("ENTER", 2900) + ["snap:alb@3150"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=3250, san=True)
    ok = rc_f == 0 and sim["snaps"][0]["fc"] == 160
    return ok, f"fsck={rc_f}, fc={sim['snaps'][0]['fc']}"


def t3_16(w: Path) -> Tuple[bool, str]:
    """#3 + #17 + #4: Book chapter dur=120s, play to tail, BACK -> APMEM_POS_DONE + sec0 done_chapters++."""
    img = w / "t3_16.img"
    out_img = w / "t3_16_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_ima_adpcm_wav(120.0)
    b.write_bytes("/audiobooks/Author/Book", "01.wav", wav)
    ap = ec.PROBES.get_apmem_probe()
    # Save pre-tail position 108s (< 120 - 10 = 110s) so apmem_resume_pos resumes at 108s,
    # then play 3.3s into the tail (>= 110s) before BACK@6200.
    ec.run_json_cmd([str(ap), "save_load_pos", str(img), "/audiobooks/Author/Book", "01.wav", str(len(wav)), "108"])
    ec.PROBES.get_m2_struct_probe()
    evs = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _press_seq("ENTER", 2900) + _press_seq("BACK", 6200)
    ec.run_fw_sim(img, events=evs, end_ms=6500, out_img=out_img)
    pos_after = ec.run_json_cmd([str(ap), "load_pos", str(out_img), "/audiobooks/Author/Book", "01.wav", str(len(wav))])
    sum_after = ec.run_json_cmd([str(ap), "load_summary", str(out_img), "/audiobooks/Author/Book"])
    ok = (
        pos_after.get("rc_load") == 0
        and pos_after.get("pos") == ec.APMEM_POS_DONE
        and sum_after.get("rc_load") == 0
        and sum_after.get("got", [0, 0, 0])[1] == 1
    )
    return ok, f"pos_after={pos_after}, sum_after={sum_after}"


def t3_17(w: Path) -> Tuple[bool, str]:
    """#17 + #9 + #16: /record-ns/Meeting.wav with UI_SKIP_TRACK vs UI_SKIP_JUMP."""
    r_spd = ec.run_json_cmd([str(ec.PROBES.get_player_probe()), "speed_mode_keys"])
    r_trk = ec.run_json_cmd([str(ec.PROBES.get_player_m4_probe())])
    ok = (
        r_spd["act_130"] == 0 and r_spd["rel_230"] == r_spd["want_jump_fwd"]
        and r_spd["dial_130"] == r_spd["want_seek_fwd"]
        and r_trk["tap150"]["rel"] == r_trk["ACT_TRACK_NEXT"]
    )
    return ok, f"spd={r_spd}, trk={r_trk['tap150']}"


def t3_18(w: Path) -> Tuple[bool, str]:
    """#10 + #7 + #1: /music/Chœur/Set A/ natural sort + title strip + UTF-8 intact."""
    img = w / "t3_18.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    for fn in ("10_Evening_Mix.wav", "2_Notes_in_a_Row.wav", "01_Morning_Session.wav"):
        b.write_bytes("/music/Chœur/Set A", fn, wav)
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("RIGHT", 2700) + _press_seq("ENTER", 2900)
        + ["snap:t0@3100"] + _press_seq("RIGHT", 3200) + ["snap:t1@3350"] + _press_seq("RIGHT", 3450) + ["snap:t2@3600"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3750)
    fns = [f["fn"] for f in sim["files"]]
    disp = [sim["snaps"][0]["rows"][0]["n"], sim["snaps"][1]["rows"][1]["n"], sim["snaps"][2]["rows"][2]["n"]]
    ok = fns == ["01_Morning_Session.wav", "2_Notes_in_a_Row.wav", "10_Evening_Mix.wav"] and disp == ["Morning Session", "Notes in a Row", "Evening Mix"]
    return ok, f"fns={fns}, disp={disp}"


def t3_19(w: Path) -> Tuple[bool, str]:
    """#5 + #2 + #3: settings.bin + OFL2 + .autoplay.state all on same card -> hidden + fsck clean."""
    img = w / "t3_19.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/A/B", "01.wav", ec.build_pcm_wav(1.0))
    ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "save_settings_and_loc", str(img)])
    ec.run_json_cmd([str(ec.PROBES.get_apmem_probe()), "save_summary", str(img), "/audiobooks/A/B", "1", "0", "1"])
    rc_f, _, _ = ec.fsck_exfat(img)
    ec.PROBES.get_m2_struct_probe()
    sim = ec.run_fw_sim(img, events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + ["snap:b@2900"], end_ms=3050)
    ok = rc_f == 0 and sim["rec_count"] == 0 and [f["fn"] for f in sim["files"]] == ["01.wav"]
    return ok, f"fsck={rc_f}, rec={sim['rec_count']}, files={[f['fn'] for f in sim['files']]}"


def t3_20(w: Path) -> Tuple[bool, str]:
    """#6 + #14 + #13: BT=1 & BT=0 ELF _ebss_hi/hot-SRAM checks + WASM build & parity."""
    lld, wasm_ld = ec.find_arm_and_wasm_linkers()
    readelf, nm = ec.find_llvm_tools()
    if not lld or not wasm_ld or not readelf or not nm:
        return False, f"missing toolchain: ld.lld={lld}, wasm-ld={wasm_ld}, readelf={readelf}, nm={nm}"
    msgs = []
    for bt in (1, 0):
        bdir = w / f"t3_20_bt{bt}"
        r = subprocess.run(
            ["make", "-C", str(ec.OPEN_FW_DIR), f"BT={bt}", f"LLD={lld}", f"BUILD_DIR={bdir}", f"{bdir}/open_fw.elf"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=300.0,
        )
        if r.returncode != 0:
            return False, f"BT={bt} build failed: {r.stderr[-200:]}"
        ok_e, msg_e = ec.check_elf_bss_hi(bdir / "open_fw.elf", bt=bt)
        if not ok_e:
            return False, f"BT={bt}: {msg_e}"
        msgs.append(f"BT={bt}: {msg_e}")
    wout = w / "t3_20_openfw.wasm"
    rw = subprocess.run(
        ["make", "-C", str(ec.OPEN_FW_DIR), "wasm", f"WASM_LD={wasm_ld}", f"WASM_OUT={wout}", f"BUILD_DIR={w / 't3_20_w'}"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=300.0,
    )
    if rw.returncode != 0:
        return False, f"wasm build failed: {rw.stderr[-200:]}"
    ok_w, msg_w = ec.check_wasm_binary(wout)
    if not ok_w:
        return False, f"wasm header check failed: {msg_w}"
    ok_p, msg_p = ec.run_wasm_trace_parity(wout, w)
    return ok_p, "; ".join(msgs) + f"; wasm: {msg_w}; parity: {msg_p}"


def t3_21(w: Path) -> Tuple[bool, str]:
    """#19 + #9 + #18: sdcard/ + usb_sync.py syncs /record with SHA-256 parity and ignores /record-ns & README.html."""
    sys.path.insert(0, str(ec.REPO_ROOT / "tools"))
    import usb_sync  # type: ignore

    prov = ec.REPO_ROOT / "tools" / "sd_provision.py"
    if not prov.is_file():
        return False, f"missing {prov}"
    mnt = w / "mnt"
    mnt.mkdir(parents=True, exist_ok=True)
    subprocess.run(["python3", str(prov), "--mount", str(mnt)], check=True, stdout=subprocess.PIPE, timeout=60.0)
    wav_r = ec.build_pcm_wav(1.5, freq_hz=550)
    wav_ns = ec.build_pcm_wav(1.5, freq_hz=770)
    (mnt / "record" / "REC_0001.wav").write_bytes(wav_r)
    (mnt / "record-ns" / "Ext.wav").write_bytes(wav_ns)
    dest = w / "synced"
    usb_sync.sync_recordings(mnt, dest, delete_after_sync=False)
    ok = (
        (dest / "REC_0001.wav").is_file()
        and (dest / "REC_0001.wav").read_bytes() == wav_r
        and not (dest / "Ext.wav").exists()
        and not (dest / "README.html").exists()
    )
    return ok, f"synced={[p.name for p in dest.glob('*')]}"


def _build_settings_bin(skip_mode: int = 0) -> bytes:
    body = struct.pack(
        "<IHBB10B2sI32s6s",
        0x3143464F,  # "OFC1"
        1,           # version
        0,           # has_last
        0,           # reserved0
        0,           # lang: UI_LANG_EN
        20,          # mic_gain
        1,           # sound_mode
        2,           # channels
        0,           # vor_enabled
        3,           # brightness_idx
        1,           # screen_off_idx
        skip_mode,   # skip_mode (0=UI_SKIP_JUMP, 2=UI_SKIP_TRACK)
        18,          # hp_vol
        18,          # spk_vol
        b"\x00\x00",
        0,
        b"\x00" * 32,
        b"\x00" * 6,
    )
    return body + struct.pack("<H", ec.crc16_ccitt_false(body))


def t3_22(w: Path) -> Tuple[bool, str]:
    """#11 + #8 + #5: Home -> Music (select row != last_loc) -> BACK -> Home -> Last reloads /music loose tracks -> BACK -> Music restores sel."""
    img = w / "t3_22.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(2.0)
    b.write_bytes("/music/Art/Alb", "01.wav", wav)
    b.write_bytes("/music", "loose1.wav", wav)
    b.write_bytes("/music", "loose2.wav", wav)
    ofl2 = ec.build_ofl2(
        2,
        [("", "", 0, 0, 0, 0, 0), ("", "", 0, 0, 0, 0, 0), ("/music", "loose1.wav", 0, 1, 2, 1, 0)],
    )
    b.write_bytes("/cassini", "last_loc.bin", ofl2)
    ec.PROBES.get_m2_struct_probe()
    # Initial Music sel is 4 (Loose tracks). Snapshot it, move LEFT once to sel=2 (Alb,
    # both non-zero and distinct from sel=4), before BACK -> Home -> Last -> BACK -> Home -> Music.
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:music_init@2620"]
        + _press_seq("LEFT", 2680) + ["snap:music@2900"]
        + _press_seq("BACK", 3050) + _press_seq("LEFT", 3250) + _press_seq("LEFT", 3450)
        + _press_seq("ENTER", 3650) + ["snap:play1@3900"]
        + _press_seq("RIGHT", 4050, 60) + ["snap:play2@4300"]
        + _press_seq("BACK", 4450) + _press_seq("RIGHT", 4650) + _press_seq("RIGHT", 4850)
        + _press_seq("ENTER", 5050) + ["snap:music_restored@5250"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=5400)
    sn = {s["tag"]: s for s in sim["snaps"]}
    mi = sn.get("music_init", {})
    m0 = sn.get("music", {})
    p1 = sn.get("play1", {})
    p2 = sn.get("play2", {})
    m1 = sn.get("music_restored", {})
    ok = (
        mi.get("scr") == 3
        and mi.get("sel") == 4
        and m0.get("scr") == 3
        and m0.get("sel") == 2
        and p1.get("scr") == 4
        and "loose1" in p1.get("player_date", "")
        and "1/2" in p1.get("play_bar_l", "")
        and "Loose" in p1.get("play_bar_l", "")
        and p2.get("scr") == 4
        and "loose2" in p2.get("player_date", "")
        and "2/2" in p2.get("play_bar_l", "")
        and m1.get("scr") == 3
        and m1.get("sel") == 2
    )
    return ok, f"mi={mi.get('sel')}, m0={m0.get('sel')}, p1={(p1.get('scr'), p1.get('player_date'), p1.get('play_bar_l'))}, p2={(p2.get('scr'), p2.get('player_date'), p2.get('play_bar_l'))}, m1={m1.get('sel')}"


def t3_23(w: Path) -> Tuple[bool, str]:
    """#9 + #17 + #5: Home -> Books (move sel) -> BACK -> Home -> Last reloads merged Files (/record & /record-ns) with NEXT -> Books restores sel."""
    wav = ec.build_pcm_wav(2.0)
    ec.PROBES.get_m2_struct_probe()

    # Sub-case A: /record/REC_0001.wav + /record/REC_0002.wav under UI_SKIP_TRACK + Books sel=1 restore
    img_a = w / "t3_23a.img"
    ba = ec.ExfatImageBuilder(img_a, size_mb=8)
    ba.write_bytes("/record", "REC_0001.wav", wav, _dos_ts(2026, 11, 20))
    ba.write_bytes("/record", "REC_0002.wav", wav, _dos_ts(2026, 11, 19))
    ba.write_bytes("/audiobooks/Auth/Book1", "01.wav", wav)
    ba.write_bytes("/audiobooks/Second/Book2", "01.wav", wav)
    ba.write_bytes("/cassini", "settings.bin", _build_settings_bin(skip_mode=2))
    ofl2_a = ec.build_ofl2(
        0,
        [("/record", "REC_0001.wav", 0, 0, 0, 1, 0), ("", "", 0, 0, 0, 0, 0), ("", "", 0, 0, 0, 0, 0)],
    )
    ba.write_bytes("/cassini", "last_loc.bin", ofl2_a)
    evs_a = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("RIGHT", 2650) + ["snap:books@2800"]
        + _press_seq("BACK", 2950) + _press_seq("LEFT", 3150) + _press_seq("LEFT", 3350)
        + _press_seq("ENTER", 3550) + ["snap:rec1@3800"]
        + _press_seq("RIGHT", 3950, 60) + ["snap:rec2@4200"]
        + _press_seq("BACK", 4350) + _press_seq("RIGHT", 4550) + _press_seq("RIGHT", 4750)
        + _press_seq("ENTER", 4950) + ["snap:books_restored@5150"]
    )
    sim_a = ec.run_fw_sim(img_a, events=evs_a, end_ms=5300)
    sna = {s["tag"]: s for s in sim_a["snaps"]}

    # Sub-case B: same filename in /record and /record-ns -> must match /record-ns/REC_0001.wav (idx 1 -> NEXT idx 2)
    img_b = w / "t3_23b.img"
    bb = ec.ExfatImageBuilder(img_b, size_mb=8)
    bb.write_bytes("/record", "REC_0001.wav", wav, _dos_ts(2026, 11, 20))
    bb.write_bytes("/record-ns", "REC_0001.wav", wav, _dos_ts(2026, 11, 19))
    bb.write_bytes("/record", "REC_0003.wav", wav, _dos_ts(2026, 11, 18))
    bb.write_bytes("/audiobooks/Auth/Book", "01.wav", wav)
    bb.write_bytes("/cassini", "settings.bin", _build_settings_bin(skip_mode=2))
    ofl2_b = ec.build_ofl2(
        0,
        [("/record-ns", "REC_0001.wav", 0, 0, 0, 1, 0), ("", "", 0, 0, 0, 0, 0), ("", "", 0, 0, 0, 0, 0)],
    )
    bb.write_bytes("/cassini", "last_loc.bin", ofl2_b)
    evs_b = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:books@2700"]
        + _press_seq("BACK", 2850) + _press_seq("LEFT", 3050) + _press_seq("LEFT", 3250)
        + _press_seq("ENTER", 3450) + ["snap:rec1@3700"]
        + _press_seq("RIGHT", 3850, 60) + ["snap:rec2@4100"]
    )
    sim_b = ec.run_fw_sim(img_b, events=evs_b, end_ms=4250)
    snb = {s["tag"]: s for s in sim_b["snaps"]}

    ok = (
        sna.get("books", {}).get("scr") == 3
        and sna.get("books", {}).get("sel") == 1
        and sna.get("rec1", {}).get("scr") == 4
        and "20 Nov" in sna.get("rec1", {}).get("player_date", "")
        and sna.get("rec2", {}).get("scr") == 4
        and "19 Nov" in sna.get("rec2", {}).get("player_date", "")
        and sim_a.get("last_fn") == "REC_0002.wav"
        and sna.get("books_restored", {}).get("scr") == 3
        and sna.get("books_restored", {}).get("sel") == 1
        and snb.get("books", {}).get("scr") == 3
        and snb.get("rec1", {}).get("scr") == 4
        and "19 Nov" in snb.get("rec1", {}).get("player_date", "")
        and snb.get("rec2", {}).get("scr") == 4
        and "18 Nov" in snb.get("rec2", {}).get("player_date", "")
        and sim_b.get("last_fn") == "REC_0003.wav"
    )
    return ok, f"a={(sna.get('books',{}).get('sel'), sna.get('rec1',{}).get('player_date'), sna.get('rec2',{}).get('player_date'), sna.get('books_restored',{}).get('sel'))}, b={(snb.get('rec1',{}).get('player_date'), snb.get('rec2',{}).get('player_date'), sim_b.get('last_fn'))}"


def t3_24(w: Path) -> Tuple[bool, str]:
    """Finding 1 regression: failed play_named_file() / play_file_at_index() on corrupt WAV leaves last_loc.bin, resume_sec & apmem intact."""
    ec.PROBES.get_m2_struct_probe()
    p_ex = ec.PROBES.get_exfat_probe()
    ap = ec.PROBES.get_apmem_probe()

    # Sub-case A: >160 files in /record so 161_bad.wav hits play_named_file() fallback -> openfw_play_file_ui() aout_start fail
    img_a = w / "t3_24a.img"
    out_a = w / "t3_24a_out.img"
    ba = ec.ExfatImageBuilder(img_a, size_mb=16)
    wav_small = ec.build_pcm_wav(0.2)
    bad_wav = ec.build_pcm_wav(0.2, sample_rate=12345)
    ba.write_bytes("/record", "161_bad.wav", bad_wav, _dos_ts(2026, 11, 1))
    for i in range(1, 161):
        ba.write_bytes("/record", f"{i:03d}.wav", wav_small, _dos_ts(2026, 11, 20))
    ofl2_a = ec.build_ofl2(
        0,
        [("/record", "161_bad.wav", 42, 7, 161, 1, 0), ("", "", 0, 0, 0, 0, 0), ("", "", 0, 0, 0, 0, 0)],
    )
    ba.write_bytes("/cassini", "last_loc.bin", ofl2_a)
    evs_a = (
        _press_seq("LEFT", 2300) + ["snap:before@2450"]
        + _press_seq("ENTER", 2550) + ["snap:after@2800"]
    )
    sim_a = ec.run_fw_sim(img_a, events=evs_a, end_ms=2950, out_img=out_a)
    sna = {s["tag"]: s for s in sim_a["snaps"]}
    ec.run_json_cmd([str(p_ex), "read", str(out_a), "/cassini/last_loc.bin", str(w / "loc_a.bin")])
    loc_a = ec.parse_ofl2((w / "loc_a.bin").read_bytes())

    # Sub-case B: Book with .autoplay auto-advancing from 01_ok.wav EOF (play_state==2) into corrupt 02_bad.wav
    img_b = w / "t3_24b.img"
    out_b = w / "t3_24b_out.img"
    bb = ec.ExfatImageBuilder(img_b, size_mb=8)
    wav_04 = ec.build_pcm_wav(0.4)
    bad_ch = b"BAD!" + (b"\x00" * 64)
    bb.write_bytes("/audiobooks/Auth/Book", "01_ok.wav", wav_04)
    bb.write_bytes("/audiobooks/Auth/Book", "02_bad.wav", bad_ch)
    bb.write_bytes("/audiobooks/Auth/Book", ".autoplay", b"")
    ec.run_json_cmd([str(ap), "save_load_pos", str(img_b), "/audiobooks/Auth/Book", "02_bad.wav", str(len(bad_ch)), "77"])
    evs_b = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _press_seq("LEFT", 2820) + _press_seq("ENTER", 2950)
        + ["snap:after_b@3750"]
    )
    sim_b = ec.run_fw_sim(img_b, events=evs_b, end_ms=3900, out_img=out_b)
    ec.run_json_cmd([str(p_ex), "read", str(out_b), "/cassini/last_loc.bin", str(w / "loc_b.bin")])
    loc_b = ec.parse_ofl2((w / "loc_b.bin").read_bytes())
    pos_bad = ec.run_json_cmd([str(ap), "load_pos", str(out_b), "/audiobooks/Auth/Book", "02_bad.wav", str(len(bad_ch))])
    sum_b = ec.run_json_cmd([str(ap), "load_summary", str(out_b), "/audiobooks/Auth/Book"])

    # Sub-case C: 44-byte truncated WAV (data_bytes > 0 in header, size == 44 on disk) after 01_ok.wav in Book
    img_c = w / "t3_24c.img"
    out_c = w / "t3_24c_out.img"
    bc = ec.ExfatImageBuilder(img_c, size_mb=8)
    trunc44 = ec.build_pcm_wav(1.0)[:44]
    bc.write_bytes("/audiobooks/Auth/Book", "01_ok.wav", wav_04)
    bc.write_bytes("/audiobooks/Auth/Book", "02_trunc44.wav", trunc44)
    bc.write_bytes("/audiobooks/Auth/Book", ".autoplay", b"")
    ec.run_json_cmd([str(ap), "save_load_pos", str(img_c), "/audiobooks/Auth/Book", "02_trunc44.wav", str(len(trunc44)), "88"])
    evs_c = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _press_seq("LEFT", 2820) + _press_seq("ENTER", 2950)
        + ["snap:after_c@3750"]
    )
    sim_c = ec.run_fw_sim(img_c, events=evs_c, end_ms=3900, out_img=out_c)
    ec.run_json_cmd([str(p_ex), "read", str(out_c), "/cassini/last_loc.bin", str(w / "loc_c.bin")])
    loc_c = ec.parse_ofl2((w / "loc_c.bin").read_bytes())
    pos_trunc = ec.run_json_cmd([str(ap), "load_pos", str(out_c), "/audiobooks/Auth/Book", "02_trunc44.wav", str(len(trunc44))])
    sum_c = ec.run_json_cmd([str(ap), "load_summary", str(out_c), "/audiobooks/Auth/Book"])

    # Sub-case D: Shuffle all skips 44-byte truncated WAV & >512B fake RIFF WAV to play 02_ok.wav;
    # Sub-case E: All-corrupt Music Shuffle exits cleanly without committing last_loc.bin.
    img_d = w / "t3_24d.img"
    out_d = w / "t3_24d_out.img"
    bd = ec.ExfatImageBuilder(img_d, size_mb=8)
    fake_gt512 = b"RIFF\xff\xff\xff\xffWAVE" + (b"\x00" * 600)
    bd.write_bytes("/music/Art/Alb", "01_trunc44.wav", trunc44)
    bd.write_bytes("/music/Art/Alb", "02_ok.wav", ec.build_pcm_wav(2.0))
    bd.write_bytes("/music/Art/Alb", "03_fake_gt512.wav", fake_gt512)
    evs_d = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("ENTER", 2700) + ["snap:shuf_ok@3000"]
        + _press_seq("BACK", 3150)
    )
    sim_d = ec.run_fw_sim(img_d, events=evs_d, end_ms=3400, out_img=out_d)
    ec.run_json_cmd([str(p_ex), "read", str(out_d), "/cassini/last_loc.bin", str(w / "loc_d.bin")], check=False)
    loc_d = ec.parse_ofl2((w / "loc_d.bin").read_bytes()) if (w / "loc_d.bin").exists() else {}

    img_e = w / "t3_24e.img"
    out_e = w / "t3_24e_out.img"
    be = ec.ExfatImageBuilder(img_e, size_mb=8)
    be.write_bytes("/music/Art/Alb", "01_trunc44.wav", trunc44)
    be.write_bytes("/music/Art/Alb", "02_fake_gt512.wav", fake_gt512)
    evs_e = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("ENTER", 2700) + ["snap:shuf_none@3000"]
    )
    sim_e = ec.run_fw_sim(img_e, events=evs_e, end_ms=3200, out_img=out_e)
    sne = {s["tag"]: s for s in sim_e["snaps"]}
    r_loc_e = ec.run_json_cmd([str(p_ex), "find", str(out_e), "/cassini/last_loc.bin"])

    # Sub-case F: 3-track /music library with unplayable final-slot track advances seed across laps
    img_f = w / "t3_24f.img"
    bf = ec.ExfatImageBuilder(img_f, size_mb=8)
    wav_06 = ec.build_pcm_wav(0.6)
    bf.write_bytes("/music/Art/Alb", "01_a.wav", wav_06)
    bf.write_bytes("/music/Art/Alb", "02_b.wav", wav_06)
    bf.write_bytes("/music/Art/Alb", "03_bad.wav", trunc44)
    evs_f = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("ENTER", 2700)
        + ["snap:f0@2900"]
        + _press_seq("RIGHT", 3000) + ["snap:f1@3200"]
        + _press_seq("RIGHT", 3400) + ["snap:f2@3600"]
        + _press_seq("RIGHT", 3800) + ["snap:f3@4000"]
        + _press_seq("RIGHT", 4200) + ["snap:f4@4400"]
        + _press_seq("RIGHT", 4600) + ["snap:f5@4800"]
        + _press_seq("BACK", 4950)
    )
    sim_f = ec.run_fw_sim(img_f, events=evs_f, end_ms=5200)
    snf = {s["tag"]: s for s in sim_f["snaps"]}
    f_seq = [snf.get(f"f{k}", {}).get("player_date", "") for k in range(6)]

    ok_a = (
        sna.get("after", {}).get("scr") == 0
        and sna.get("after", {}).get("pstate") == 0
        and sim_a.get("last_fn") == "161_bad.wav"
        and loc_a.get("crc_ok") is True
        and loc_a.get("active_lib") == 0
        and loc_a.get("libs", [{}])[0].get("filename") == "161_bad.wav"
        and loc_a.get("libs", [{}])[0].get("resume_sec") == 42
        and loc_a.get("libs", [{}])[0].get("item_idx") == 7
        and loc_a.get("libs", [{}])[0].get("item_total") == 161
    )
    ok_b = (
        sim_b.get("last_fn") == "01_ok.wav"
        and loc_b.get("crc_ok") is True
        and loc_b.get("active_lib") == 1
        and loc_b.get("libs", [{}, {}])[1].get("filename") == "01_ok.wav"
        and loc_b.get("libs", [{}, {}])[1].get("item_idx") == 1
        and loc_b.get("libs", [{}, {}])[1].get("item_total") == 2
        and pos_bad["rc_load"] == 0
        and pos_bad["pos"] == 77
        and sum_b.get("rc_load") == 0
        and sum_b.get("got", [0, 0, 0])[1] == 1
    )
    ok_c = (
        sim_c.get("last_fn") == "01_ok.wav"
        and loc_c.get("crc_ok") is True
        and loc_c.get("active_lib") == 1
        and loc_c.get("libs", [{}, {}])[1].get("filename") == "01_ok.wav"
        and loc_c.get("libs", [{}, {}])[1].get("item_idx") == 1
        and loc_c.get("libs", [{}, {}])[1].get("item_total") == 2
        and pos_trunc["rc_load"] == 0
        and pos_trunc["pos"] == 88
        and sum_c.get("rc_load") == 0
        and sum_c.get("got", [0, 0, 0])[1] == 1
    )
    ok_d = (
        sim_d.get("last_fn") == "02_ok.wav"
        and loc_d.get("crc_ok") is True
        and loc_d.get("active_lib") == 2
        and loc_d.get("libs", [{}, {}, {}])[2].get("filename") == "02_ok.wav"
        and loc_d.get("libs", [{}, {}, {}])[2].get("shuffle") == 1
    )
    ok_e = (
        sne.get("shuf_none", {}).get("scr") == 3
        and sim_e.get("last_fn", "") == ""
        and r_loc_e["rc"] != 0
    )
    ok_f = (
        all(fn in ("a", "b") for fn in f_seq)
        and f_seq[0] != f_seq[1]
        and f_seq[2] != f_seq[3]
        and f_seq[4] != f_seq[5]
        and len({tuple(f_seq[0:2]), tuple(f_seq[2:4]), tuple(f_seq[4:6])}) >= 2
    )
    return (
        ok_a and ok_b and ok_c and ok_d and ok_e and ok_f,
        f"ok_a={ok_a}, ok_b={ok_b}, ok_c={ok_c} sum_c={sum_c}, ok_d={ok_d} last_d={sim_d.get('last_fn')}, ok_e={ok_e} scr_e={sne.get('shuf_none',{}).get('scr')}, ok_f={ok_f} f_seq={f_seq}",
    )


def t3_25(w: Path) -> Tuple[bool, str]:
    """REC interrupts a chapter in its tail: defer both DONE and the summary until close."""
    img = w / "book.img"
    book, name = "/audiobooks/Author/Book", "01.wav"
    wav = ec.build_ima_adpcm_wav(120.0)
    ec.ExfatImageBuilder(img, size_mb=8).write_bytes(book, name, wav)
    probe = str(ec.PROBES.get_apmem_probe())
    tag = str(len(wav))
    seed = ec.run_json_cmd([probe, "save_load_pos", str(img), book, name, tag, "108"])
    assert seed["rc_save"] == 0
    events = (_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700)
              + _press_seq("ENTER", 2900) + ["rec:1@6200", "snap:recording@7100"])

    # Inspect the actual slot and header, not just the model. Start both runs on
    # the same initial card; only the second sees the switch return to OFF.
    for stage, extra, end, pos, done in [
        ("recording", [], 7400, 108, 0),
        ("closed", ["rec:0@7600"], 9100, ec.APMEM_POS_DONE, 1),
    ]:
        out = w / f"{stage}.img"
        sim = ec.run_fw_sim(img, events=events + extra, end_ms=end, out_img=out)
        slot = ec.run_json_cmd([probe, "load_pos", str(out), book, name, tag])
        summary = ec.run_json_cmd([probe, "load_summary", str(out), book])
        if (sim["snaps"][0]["scr"] != 1 or slot["rc_load"] != 0 or slot["pos"] != pos
                or summary["rc_load"] != 0 or summary["got"] != [1, done, 1]):
            return False, f"{stage}: screen={sim['snaps'][0]['scr']} slot={slot} summary={summary}"
    return True, "chapter slot and summary deferred until recording closed"


def t3_26(w: Path) -> Tuple[bool, str]:
    """Playback sweep regressions: tail power-off snap (#5), DONE replay 0:00 pause (#7), replaced chapter size_tag reset (#8), & inactive Files cursor delete (#16)."""
    ap = str(ec.PROBES.get_apmem_probe())
    p_ex = str(ec.PROBES.get_exfat_probe())

    # Sub-case A (#5): Clean power-off inside last APMEM_TAIL_SEC of a /record track snaps last_loc.bin resume_sec to 0.
    img_a = w / "t3_26a.img"
    out_a = w / "t3_26a_out.img"
    ba = ec.ExfatImageBuilder(img_a, size_mb=8)
    ba.write_bytes("/record", "REC_0001.wav", ec.build_ima_adpcm_wav(120.0))
    ba.write_bytes("/cassini", "last_loc.bin", ec.build_ofl2(
        0, [("/record", "REC_0001.wav", 114, 1, 1, 1, 0), ("", "", 0, 0, 0, 0, 0), ("", "", 0, 0, 0, 0, 0)]
    ))
    # Boot -> LEFT (Home "Last") -> ENTER (play at 114s) -> at t=3.8s (~115s, inside 120-10=110s tail!) hold power off
    evs_a = _press_seq("LEFT", 2300) + _press_seq("ENTER", 2500) + ["pwr:long@3800"]
    ec.run_fw_sim(img_a, events=evs_a, end_ms=5000, out_img=out_a)
    ec.run_json_cmd([p_ex, "read", str(out_a), "/cassini/last_loc.bin", str(w / "loc_26a.bin")])
    loc_a = ec.parse_ofl2((w / "loc_26a.bin").read_bytes())
    ok_a = loc_a.get("crc_ok") is True and loc_a["libs"][0]["resume_sec"] == 0

    # Sub-case B (#7): Replaying a DONE chapter and pausing immediately at 0:00 clears DONE and decrements done_chapters.
    img_b = w / "t3_26b.img"
    out_b = w / "t3_26b_out.img"
    book_b = "/audiobooks/Author/Book"
    wav_b = ec.build_ima_adpcm_wav(60.0)
    bb = ec.ExfatImageBuilder(img_b, size_mb=8)
    bb.write_bytes(book_b, "01.wav", wav_b)
    ec.run_json_cmd([ap, "save_load_pos", str(img_b), book_b, "01.wav", str(len(wav_b)), str(ec.APMEM_POS_DONE)])
    ec.run_json_cmd([ap, "save_summary", str(img_b), book_b, "1", "1", "1"])
    evs_b = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600)
        + _press_seq("ENTER", 2700) + _press_seq("ENTER", 2900)
        + _press_seq("ENTER", 3150) + ["snap:paused0@3350"]
    )
    sim_b = ec.run_fw_sim(img_b, events=evs_b, end_ms=3600, out_img=out_b)
    slot_b = ec.run_json_cmd([ap, "load_pos", str(out_b), book_b, "01.wav", str(len(wav_b))])
    sum_b = ec.run_json_cmd([ap, "load_summary", str(out_b), book_b])
    ok_b = (
        sim_b["snaps"][0]["scr"] == 4
        and sim_b["snaps"][0]["pos"] == 0
        and slot_b["rc_load"] == -1  # pos 0 clears APMEM_POS_DONE slot!
        and sum_b["rc_load"] == 0
        and sum_b["got"] == [1, 0, 1]
    )

    # Sub-case C (#8): Replacing a book chapter file on SD (changing size_tag while .autoplay.state exists) resets stale last_loc.bin resume_sec -> 0.
    img_c = w / "t3_26c.img"
    bc = ec.ExfatImageBuilder(img_c, size_mb=8)
    old_wav = ec.build_ima_adpcm_wav(60.0)
    new_wav = ec.build_ima_adpcm_wav(90.0)
    bc.write_bytes(book_b, "01.wav", new_wav)
    ec.run_json_cmd([ap, "save_load_pos", str(img_c), book_b, "01.wav", str(len(old_wav)), "42"])
    bc.write_bytes("/cassini", "last_loc.bin", ec.build_ofl2(
        1, [("", "", 0, 0, 0, 0, 0), (book_b, "01.wav", 42, 1, 1, 1, 0), ("", "", 0, 0, 0, 0, 0)]
    ))
    evs_c = _press_seq("LEFT", 2300) + _press_seq("ENTER", 2500) + ["snap:play_c@2750"]
    sim_c = ec.run_fw_sim(img_c, events=evs_c, end_ms=3000)
    ok_c = sim_c["snaps"][0]["scr"] == 4 and sim_c["snaps"][0]["pos"] <= 1

    # Sub-case D (#16): Deleting the recording stored in inactive lib[0] while active_lib=1 (Books) clears lib[0] in last_loc.bin.
    img_d = w / "t3_26d.img"
    out_d = w / "t3_26d_out.img"
    bd = ec.ExfatImageBuilder(img_d, size_mb=8)
    bd.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(3.0))
    bd.write_bytes(book_b, "01.wav", ec.build_pcm_wav(10.0))
    bd.write_bytes("/cassini", "last_loc.bin", ec.build_ofl2(
        1, [("/record", "REC_0001.wav", 2, 1, 1, 1, 0), (book_b, "01.wav", 5, 1, 1, 1, 0), ("", "", 0, 0, 0, 0, 0)]
    ))
    # Boot on Home (tile 0 = Recordings) -> ENTER (open Recordings) -> Hold ENTER >=700 ms (open Delete modal) -> Hold ENTER >=1200 ms (confirm delete)
    evs_d = (
        _press_seq("ENTER", 2300)
        + _press_seq("ENTER", 2600, 800)
        + _press_seq("ENTER", 3600, 1350)
    )
    ec.run_fw_sim(img_d, events=evs_d, end_ms=5300, out_img=out_d)
    ec.run_json_cmd([p_ex, "read", str(out_d), "/cassini/last_loc.bin", str(w / "loc_26d.bin")])
    loc_d = ec.parse_ofl2((w / "loc_26d.bin").read_bytes())
    ok_d = (
        loc_d.get("crc_ok") is True
        and loc_d["active_lib"] == 1
        and loc_d["libs"][0]["valid"] == 0
        and loc_d["libs"][0]["filename"] == ""
        and loc_d["libs"][1]["valid"] == 1
        and loc_d["libs"][1]["filename"] == "01.wav"
        and loc_d["libs"][1]["resume_sec"] == 5
    )

    return (
        ok_a and ok_b and ok_c and ok_d,
        f"ok_a={ok_a} ({loc_a.get('libs',[{}])[0].get('resume_sec')}), ok_b={ok_b} (slot={slot_b}, sum={sum_b}), ok_c={ok_c} (pos={sim_c['snaps'][0]['pos']}), ok_d={ok_d} (libs={loc_d.get('libs')})",
    )


TIER3_CASES: List[Tuple[str, str, Callable[[Path], Tuple[bool, str]]]] = [
    ("T3-01", "Pairwise", t3_01), ("T3-02", "Pairwise", t3_02), ("T3-03", "Pairwise", t3_03),
    ("T3-04", "Pairwise", t3_04), ("T3-05", "Pairwise", t3_05), ("T3-06", "Pairwise", t3_06),
    ("T3-07", "Pairwise", t3_07), ("T3-08", "Pairwise", t3_08), ("T3-09", "Pairwise", t3_09),
    ("T3-10", "Pairwise", t3_10), ("T3-11", "Pairwise", t3_11), ("T3-12", "Pairwise", t3_12),
    ("T3-13", "Pairwise", t3_13), ("T3-14", "Pairwise", t3_14), ("T3-15", "Pairwise", t3_15),
    ("T3-16", "Pairwise", t3_16), ("T3-17", "Pairwise", t3_17), ("T3-18", "Pairwise", t3_18),
    ("T3-19", "Pairwise", t3_19), ("T3-20", "Pairwise", t3_20), ("T3-21", "Pairwise", t3_21),
    ("T3-22", "Pairwise", t3_22), ("T3-23", "Pairwise", t3_23), ("T3-24", "Pairwise", t3_24),
    ("T3-25", "Pairwise", t3_25), ("T3-26", "Pairwise", t3_26),
]
