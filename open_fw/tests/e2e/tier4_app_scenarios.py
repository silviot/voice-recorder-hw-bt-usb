#!/usr/bin/env python3
"""
Tier 4 — Real-World End-to-End Application Scenarios.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import zlib
from typing import Any, Callable, Dict, List, Tuple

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


def t4_01(w: Path) -> Tuple[bool, str]:
    """Fresh Card Provisioning & Empty Boot."""
    prov = ec.REPO_ROOT / "tools" / "sd_provision.py"
    if not prov.is_file():
        return False, f"missing {prov}"
    img = w / "t4_01.img"
    ec.create_blank_exfat(img, size_mb=8)
    res = subprocess.run(
        ["python3", str(prov), "--image", str(img)],
        check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60.0,
    )
    rc_f, _, err_f = ec.fsck_exfat(img)
    exfat_probe = ec.PROBES.get_exfat_probe()
    for d in ("/record", "/record-ns", "/audiobooks", "/music", "/cassini"):
        fnd = ec.run_json_cmd([str(exfat_probe), "find", str(img), d])
        if fnd.get("rc") != 0 or fnd.get("is_dir") != 1:
            return False, f"missing provisioned dir {d}: {fnd}"
    sd_dir = ec.REPO_ROOT / "sdcard"
    for idx, (sd_p, host_p) in enumerate([
        ("/README.html", sd_dir / "README.html"),
        ("/record/README.html", sd_dir / "record" / "README.html"),
        ("/record-ns/README.html", sd_dir / "record-ns" / "README.html"),
        ("/audiobooks/README.html", sd_dir / "audiobooks" / "README.html"),
        ("/music/README.html", sd_dir / "music" / "README.html"),
        ("/cassini/README.html", sd_dir / "cassini" / "README.html"),
    ]):
        out_p = w / f"t4_01_readme_{idx}.html"
        rr = ec.run_json_cmd([str(exfat_probe), "read", str(img), sd_p, str(out_p)])
        if rr.get("rc") != 0 or not out_p.exists() or out_p.read_bytes() != host_p.read_bytes():
            return False, f"README mismatch for {sd_p}: rr={rr}"
    sim = ec.run_fw_sim(img, events=["snap:home@2300"] + _press_seq("ENTER", 2450) + ["snap:files@2700"], end_ms=2800)
    sh, sf = sim["snaps"]

    # Also verify fresh card with /record/Meeting.wav (no settings.bin / last_loc.bin):
    # 1) Home Last tile plays Meeting.wav directly; 2) VOL_UP during playback persists spk_vol in settings.bin
    fresh_img = w / "t4_01_fresh.img"
    fresh_out = w / "t4_01_fresh_out.img"
    bf = ec.ExfatImageBuilder(fresh_img, size_mb=8)
    bf.write_bytes("/record", "Meeting.wav", ec.build_pcm_wav(10.0))
    sim_last = ec.run_fw_sim(
        fresh_img,
        events=_press_seq("LEFT", 2300) + _press_seq("ENTER", 2500) + ["snap:play@2750"]
        + _press_seq("VOL_UP", 2900) + _press_seq("BACK", 3100),
        end_ms=3350,
        out_img=fresh_out,
    )
    set_res = ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "load_settings", str(fresh_out)], check=False)
    last_ok = (
        len(sim_last["snaps"]) == 1
        and sim_last["snaps"][0]["scr"] == 4
        and set_res.get("rc") == 0
        and set_res.get("spk_vol") == 22
    )
    ok = (
        res.returncode == 0 and rc_f == 0 and sh["vis_n"] == 4
        and sim["books_count"] == 0 and sim["music_count"] == 0 and sf["fc"] == 0
        and last_ok
    )
    return ok, f"fsck={rc_f} {err_f}, vis_n={sh['vis_n']}, fc={sf['fc']}, last_scr={sim_last['snaps'][0]['scr'] if sim_last['snaps'] else None}, set={set_res}"


def t4_02(w: Path) -> Tuple[bool, str]:
    """Audiobook Conversion, Multi-Chapter Listening, Pre-BACK Durability & Done Non-Double-Count."""
    tool = _require_media_tool()
    src = w / "jekyll_src"
    src.mkdir(parents=True)
    wav = ec.build_pcm_wav(1.0)
    for i in range(1, 11):
        (src / f"{i:02d}_Chapter_{i}.wav").write_bytes(wav)
    (src / "03_Chapter_3.srt").write_text("1\n00:00:00,100 --> 00:00:00,800\nDr Jekyll was quite at ease\n", encoding="utf-8")
    dest = w / "sd_stage"
    subprocess.run(
        ["python3", str(tool), str(src), "--dest", str(dest), "--type", "books", "--author", "Stevenson", "--book", "Jekyll Hyde"],
        check=True, stdout=subprocess.PIPE, timeout=60.0,
    )
    img = w / "t4_02.img"
    out_img = w / "t4_02_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    _populate_from_dir(b, dest)
    ec.PROBES.get_m2_struct_probe()
    # Boot -> Home -> enter Books -> Stevenson -> enter Jekyll Hyde -> play ch1 (1s) to EOF -> advances to ch2 (1s) -> EOF -> BACK
    evs = (
        ["snap:home@2300"]
        + _press_seq("RIGHT", 2400) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700)
        + _press_seq("ENTER", 2800) + _press_seq("ENTER", 3000)
        + _press_seq("BACK", 5600)
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=6000, out_img=out_img)
    ap = ec.PROBES.get_apmem_probe()
    ex_bin = ec.PROBES.get_exfat_probe()
    sum_after = ec.run_json_cmd([str(ap), "load_summary", str(out_img), "/audiobooks/Stevenson/Jekyll Hyde"])
    ec.run_json_cmd([str(ex_bin), "read", str(out_img), "/cassini/last_loc.bin", str(w / "loc.bin")], check=False)
    ofl2 = ec.parse_ofl2((w / "loc.bin").read_bytes()) if (w / "loc.bin").exists() else {}

    # Verify cold boot from out_img populates Home Books tile detail from persisted OFL2 + apmem
    cold = ec.run_fw_sim(out_img, events=["snap:home@2300"], end_ms=2450)
    cold_books_d = cold["snaps"][0].get("home_d1", ["", "", ""])[2]

    # Guard against double-increment when replaying already-DONE ch1 to EOF
    out_replay = w / "t4_02_replay.img"
    ec.run_fw_sim(
        out_img,
        events=_press_seq("RIGHT", 2300) + _press_seq("RIGHT", 2450) + _press_seq("ENTER", 2650) + _press_seq("ENTER", 2750)
        + _press_seq("ENTER", 2850) + _press_seq("LEFT", 3050) + _press_seq("ENTER", 3200)
        + _press_seq("BACK", 4600),
        end_ms=4900,
        out_img=out_replay,
    )
    sum_replay = ec.run_json_cmd([str(ap), "load_summary", str(out_replay), "/audiobooks/Stevenson/Jekyll Hyde"])

    # Pre-BACK durability checks (no BACK pressed before out_img write + cold boot on each)
    long_img = w / "t4_02_long.img"
    bl = ec.ExfatImageBuilder(long_img, size_mb=16)
    long_wav = ec.build_pcm_wav(25.0)
    bl.write_bytes("/audiobooks/Stevenson/Jekyll Hyde", "01_Chapter_1.wav", long_wav)
    bl.write_bytes("/audiobooks/Stevenson/Jekyll Hyde", "02_Chapter_2.wav", long_wav)

    # 1) Periodic low-bat (<3500 mV -> 15s) pre-BACK save
    img_per = w / "t4_02_per.img"
    ec.run_fw_sim(
        long_img,
        events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _press_seq("ENTER", 2900),
        end_ms=19200,
        vbat_mv=3460,
        out_img=img_per,
    )
    pos_per = ec.run_json_cmd([str(ap), "load_pos", str(img_per), "/audiobooks/Stevenson/Jekyll Hyde", "01_Chapter_1.wav", str(len(long_wav))])
    cold_per = ec.run_fw_sim(img_per, events=["snap:home@2300"], end_ms=2450)

    # 2) Pause coalesce pre-BACK save
    img_pau = w / "t4_02_pau.img"
    ec.run_fw_sim(
        long_img,
        events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _press_seq("ENTER", 2900)
        + _press_seq("ENTER", 6200),
        end_ms=6600,
        out_img=img_pau,
    )
    pos_pau = ec.run_json_cmd([str(ap), "load_pos", str(img_pau), "/audiobooks/Stevenson/Jekyll Hyde", "01_Chapter_1.wav", str(len(long_wav))])
    cold_pau = ec.run_fw_sim(img_pau, events=["snap:home@2300"], end_ms=2450)

    # 3) Track switch (RIGHT ch1 -> ch2) pre-BACK save (requires UI_SKIP_TRACK=2 in settings.bin)
    sw_src_img = w / "t4_02_sw_src.img"
    shutil.copyfile(long_img, sw_src_img)
    ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "save_settings_and_loc", str(sw_src_img), "0", "2"])
    img_sw = w / "t4_02_sw.img"
    ec.run_fw_sim(
        sw_src_img,
        events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _press_seq("ENTER", 2900)
        + _press_seq("RIGHT", 5800),
        end_ms=6500,
        out_img=img_sw,
    )
    sum_sw = ec.run_json_cmd([str(ap), "load_summary", str(img_sw), "/audiobooks/Stevenson/Jekyll Hyde"])
    ec.run_json_cmd([str(ex_bin), "read", str(img_sw), "/cassini/last_loc.bin", str(w / "loc_sw.bin")], check=False)
    ofl2_sw = ec.parse_ofl2((w / "loc_sw.bin").read_bytes()) if (w / "loc_sw.bin").exists() else {}

    ok = (
        sim["snaps"][0]["vis_n"] == 5
        and "Jekyll Hyde" in cold_books_d
        and sum_after.get("got", [0, 0, 0])[1] >= 2
        and sum_replay.get("got", [0, 0, 0])[1] == sum_after.get("got", [0, 0, 0])[1]
        and ofl2.get("active_lib") == 1
        and ofl2.get("libs", [{}])[1].get("valid") == 1
        and pos_per.get("rc_load") == 0 and 10 <= pos_per.get("pos", 0) < 20
        and cold_per["snaps"][0].get("has_last") == 1 and 10 <= cold_per["snaps"][0].get("last_res", 0) < 20
        and pos_pau.get("rc_load") == 0 and 2 <= pos_pau.get("pos", 0) < 10
        and cold_pau["snaps"][0].get("has_last") == 1 and 2 <= cold_pau["snaps"][0].get("last_res", 0) < 10
        and sum_sw.get("got", [0, 0, 0])[2] == 2
        and ofl2_sw.get("libs", [{}])[1].get("filename") == "02_Chapter_2.wav"
    )
    return ok, (
        f"sum={sum_after.get('got')}, replay={sum_replay.get('got')}, cold_books={cold_books_d!r}, "
        f"per={pos_per}, pau={pos_pau}, sw_sum={sum_sw.get('got')}, sw_fn={ofl2_sw.get('libs', [None,{}])[1].get('filename')!r}"
    )


def t4_03(w: Path) -> Tuple[bool, str]:
    """Multi-Author Library Navigation & Resume."""
    img = w / "t4_03.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav = ec.build_pcm_wav(2.0)
    b.write_bytes("/audiobooks/Austen/Emma", "01.wav", wav)
    b.write_bytes("/audiobooks/Austen/Persuasion", "01.wav", wav)
    b.write_bytes("/audiobooks/Melville/Moby Dick", "01.wav", wav)
    b.write_bytes("/audiobooks/Stevenson/Jekyll Hyde", "01.wav", wav)
    b.write_bytes("/audiobooks/Stevenson/Treasure Island", "01.wav", wav)
    b.write_bytes("/audiobooks/Pinocchio", "01.wav", wav)
    ap = ec.PROBES.get_apmem_probe()
    ec.run_json_cmd([str(ap), "save_summary", str(img), "/audiobooks/Austen/Emma", "1", "1", "1"])
    ec.run_json_cmd([str(ap), "save_load_pos", str(img), "/audiobooks/Austen/Emma", "01.wav", str(len(wav)), str(ec.APMEM_POS_DONE)])
    ofl2 = ec.build_ofl2(1, [("", "", 0, 0, 0, 0, 0), ("/audiobooks/Stevenson/Jekyll Hyde", "01.wav", 1, 1, 1, 1, 0), ("", "", 0, 0, 0, 0, 0)])
    b.write_bytes("/cassini", "last_loc.bin", ofl2)
    ec.PROBES.get_m2_struct_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:open@2700"]
        + _press_seq("VOL_UP", 2800) + ["snap:mel@2950"]
        + _press_seq("VOL_UP", 3050) + ["snap:aus@3200"]
        + _press_seq("ENTER", 3300) + _press_seq("ENTER", 3400) + _press_seq("ENTER", 3500) + ["snap:play_emma@3700"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3850)
    sn = {s["tag"]: s for s in sim["snaps"]}
    ok = (
        sn["open"]["sel"] == 2 and "Stevenson" in sn["open"]["rows"][2]["n"]
        and sn["mel"]["sel"] == 1 and "Melville" in sn["mel"]["rows"][1]["n"]
        and sn["aus"]["sel"] == 0 and "Austen" in sn["aus"]["rows"][0]["n"]
        and sn["play_emma"]["scr"] == 4
        and sn["play_emma"]["pos"] == 0
    )
    if not ok:
        return False, f"snaps={sn}"

    # A long OK press (0.7 s) opens a book and plays a chapter like a short one. Hold-OK is Delete only for a
    # recording in the Recordings list; in Books a long press used to be swallowed and did nothing.
    evs_hold = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:root@2700"]
        + _press_seq("ENTER", 2750) + _hold_seq("ENTER", 2900, 700) + ["snap:book@3700"]
        + _hold_seq("ENTER", 3800, 700) + ["snap:play@4700"]
    )
    sim_h = ec.run_fw_sim(img, events=evs_hold, end_ms=4850)
    sh = {s["tag"]: s for s in sim_h["snaps"]}
    hold_ok = (
        sh["root"]["scr"] == 3
        and sh["book"]["scr"] == 3
        and sh["book"]["rows"] != sh["root"]["rows"]
        and sh["play"]["scr"] == 4
    )
    return hold_ok, f"long OK in Books: snaps={sh}"


def t4_04(w: Path) -> Tuple[bool, str]:
    """Full Music Library, Shuffle All & Album Playback."""
    img = w / "t4_04.img"
    out_img = w / "t4_04_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=32)
    wav = ec.build_pcm_wav(4.0)
    # 21 albums (248 tracks): Live Set 01 has 5 tracks
    counts = [12] * 17 + [5, 12, 12, 15]  # 204 + 44 = 248
    for idx, cnt in enumerate(counts):
        art = "Test Artist" if idx == 17 else f"Artist{(idx%4)+1}"
        alb = "Live Set 01" if idx == 17 else f"Album{idx+1:02d}"
        for t in range(1, cnt + 1):
            b.write_bytes(f"/music/{art}/{alb}", f"{t:02d}_A{idx+1:02d}T{t:02d}.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:mroot@2700"]
        + _press_seq("ENTER", 2850) + ["snap:sh0@3050"]
    )
    tm = 3200
    for i in range(1, 20):
        evs += _press_seq("RIGHT", tm, 60) + [f"snap:sh{i}@{tm + 130}"]
        tm += 180
    evs += _press_seq("BACK", tm + 100) + _press_seq("BACK", tm + 300) + ["snap:end@8000"]
    sim = ec.run_fw_sim(img, events=evs, end_ms=8200, out_img=out_img)
    shuf_snaps = [s for s in sim["snaps"] if s["tag"].startswith("sh")]
    shuf_tracks = [s["player_date"] for s in shuf_snaps]

    # Verify Music last-played play mark (UI_MARK_PLAY=1) on both /music root album and track inside album
    m_img = w / "t4_04_mark.img"
    m_out = w / "t4_04_mark_out.img"
    bm = ec.ExfatImageBuilder(m_img, size_mb=8)
    mw = ec.build_pcm_wav(2.0)
    bm.write_bytes("/music/Test Artist/Live Set 01", "01_Opening.wav", mw)
    bm.write_bytes("/music/Test Artist/Live Set 01", "02_Closing.wav", mw)
    bm.write_bytes("/music/Artist2/OtherAlb", "01_Track.wav", mw)
    evs_m = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("RIGHT", 2700) + _press_seq("RIGHT", 2850) + _press_seq("ENTER", 3050)
        + _press_seq("RIGHT", 3250) + _press_seq("ENTER", 3450)
        + _press_seq("BACK", 3900)
    )
    sim_trk = ec.run_fw_sim(m_img, events=evs_m, end_ms=4150, out_img=m_out)
    sim_root = ec.run_fw_sim(m_out, events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500), end_ms=2750)
    trk_marks = {f["fn"]: f["mark"] for f in sim_trk["files"]}
    alb_marks = {f["fn"]: f["mark"] for f in sim_root["files"]}

    # Last must rebuild the queue as well as restore the playhead. Let the
    # first track drain naturally, leave the second, then boot from the card.
    for folder in ("/music", "/music/Band/Album"):
        card = w / ("loose.img" if folder == "/music" else "album.img")
        saved = card.with_suffix(".saved.img")
        library = ec.ExfatImageBuilder(card, size_mb=8)
        library.write_bytes(folder, "01_First.wav", ec.build_pcm_wav(2.0))
        library.write_bytes(folder, "02_Second.wav", ec.build_pcm_wav(20.0))
        empty = ("", "", 0, 0, 0, 0, 0)
        library.write_bytes("/cassini", "last_loc.bin", ec.build_ofl2(
            2, [empty, empty, (folder, "01_First.wav", 0, 1, 2, 1, 0)]))
        last = _press_seq("LEFT", 2300) + _press_seq("ENTER", 2500)
        # Music taps skip tracks even with the default 10-second jump setting.
        taps = last + _press_seq("RIGHT", 2950) + ["snap:next@3350"]
        taps += _press_seq("LEFT", 3500) + ["snap:prev@3900"]
        nxt, prev = ec.run_fw_sim(card, events=taps, end_ms=4100)["snaps"]
        if "Second" not in nxt["player_date"] or "First" not in prev["player_date"]:
            return False, f"{folder} tap NEXT/PREV: {nxt['player_date']} / {prev['player_date']}"
        play = ec.run_fw_sim(card, events=last + ["snap:first@3000", "snap:second@7100"]
                             + _press_seq("BACK", 7900), end_ms=8300, out_img=saved)
        first, second = play["snaps"]
        cold = ec.run_fw_sim(saved, events=last + ["snap:cold@2850"], end_ms=3100)["snaps"][0]
        if not ("First" in first["player_date"] and "Second" in second["player_date"]
                and cold["scr"] == 4 and cold["player_date"] == second["player_date"]
                and 2 <= cold["pos"] <= 4):
            return False, f"{folder} advance/resume {[(x['scr'], x['player_date'], x['pos']) for x in (first, second, cold)]}"

    ok = (
        sim["snaps"][0]["scr"] == 3
        and sim["snaps"][0]["sel"] == 0
        and len(shuf_snaps) == 20
        and all(s["scr"] == 4 and len(s["player_date"]) > 0 for s in shuf_snaps)
        and len(set(shuf_tracks)) == 20
        and trk_marks.get("02_Closing.wav") == 1
        and trk_marks.get("01_Opening.wav") == 0
        and alb_marks.get("Live Set 01") == 1
        and alb_marks.get("OtherAlb") == 0
    )
    return ok, f"mroot=({sim['snaps'][0]['scr']},{sim['snaps'][0]['sel']}), shuf_unique={len(set(shuf_tracks))}/20, trk_marks={trk_marks}, alb_marks={alb_marks}"


def t4_05(w: Path) -> Tuple[bool, str]:
    """Voice Recording + External /record-ns + Phone Sync."""
    img = w / "t4_05.img"
    out_img = w / "t4_05_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(2.0)
    b.write_bytes("/record", "REC_0001.wav", wav, _dos_ts(2026, 11, 15, 10, 0))
    b.write_bytes("/record-ns", "Standup_12_Nov.wav", wav, _dos_ts(2026, 11, 12, 10, 0))
    b.write_bytes("/record-ns", "Standup_12_Nov.cwx", ec.build_cwx1([(0, 800, 0, 1, "Standup")]), _dos_ts(2026, 11, 12, 10, 0))
    b.write_bytes("/cassini", "old.wav", wav, _dos_ts(2026, 11, 20, 10, 0))

    xr = ec.run_json_cmd([str(ec.PROBES.get_xrec_probe()), "ls_and_put", str(img), "REC_0001.cwx"])
    evs = (
        _press_seq("ENTER", 2300) + ["snap:list@2550"]
        + _press_seq("RIGHT", 2700)
        + _hold_seq("ENTER", 2900, 700) + ["snap:del@3700"]
        + _hold_seq("ENTER", 3850, 1350) + ["snap:after@5350"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=5450, out_img=out_img)
    after_names = [f["fn"] for f in sim["files"]]
    ok = (
        "REC_0001.wav" in xr["ls"] and "Standup_12_Nov.wav" not in xr["ls"] and "old.wav" not in xr["ls"]
        and "OK" in xr["putend_reply"]
        and after_names == ["REC_0001.wav"] and sim["files"][0]["tr"] == 1
    )
    if not ok:
        return False, f"ls={xr['ls']!r}, putend={xr['putend_reply']!r}, after={after_names}"

    # Verify Files bookmark survives visiting Books and returning to Files
    rec_img = w / "t4_05_rec_res.img"
    br = ec.ExfatImageBuilder(rec_img, size_mb=8)
    br.write_bytes("/record", "Meeting.wav", ec.build_pcm_wav(15.0))
    br.write_bytes("/audiobooks/Author/Book", "01.wav", ec.build_pcm_wav(5.0))
    evs_r = (
        _press_seq("ENTER", 2300) + _press_seq("ENTER", 2500)
        + _press_seq("BACK", 6100) + _press_seq("BACK", 6300)
        + _press_seq("RIGHT", 6500) + _press_seq("ENTER", 6700) + _press_seq("BACK", 6900)
        + _press_seq("LEFT", 7100) + _press_seq("ENTER", 7300) + ["snap:files_ret@7500"]
        + _press_seq("ENTER", 7650) + ["snap:reopen@7850"]
    )
    sim_r = ec.run_fw_sim(rec_img, events=evs_r, end_ms=8000)
    reopen_s = sim_r["snaps"][-1]
    res_f = [f for f in sim_r["files"] if f["fn"] == "Meeting.wav"]

    # Also verify cold boot with active_lib=1 (Books) preserves Files bookmark when opening Files
    cold_img = w / "t4_05_cold_books.img"
    bc = ec.ExfatImageBuilder(cold_img, size_mb=8)
    bc.write_bytes("/record", "Meeting.wav", ec.build_pcm_wav(15.0))
    bc.write_bytes("/audiobooks/Author/Book", "01.wav", ec.build_pcm_wav(5.0))
    bc.write_bytes("/cassini", "last_loc.bin", ec.build_ofl2(1, [
        ("/record", "Meeting.wav", 8, 0, 0, 1, 0),
        ("/audiobooks/Author/Book", "01.wav", 2, 1, 1, 1, 0),
        ("", "", 0, 0, 0, 0, 0),
    ]))
    sim_cold = ec.run_fw_sim(
        cold_img,
        events=_press_seq("ENTER", 2300) + _press_seq("ENTER", 2550) + ["snap:cold_play@2800"],
        end_ms=3000,
    )
    cold_s = sim_cold["snaps"][0]
    cold_f = [f for f in sim_cold["files"] if f["fn"] == "Meeting.wav"]
    ok_r = (
        reopen_s["scr"] == 4
        and reopen_s["pos"] >= 2
        and len(res_f) == 1
        and res_f[0]["res"] >= 2
        and res_f[0]["unp"] == 0
        and cold_s["scr"] == 4
        and cold_s["pos"] >= 7
        and len(cold_f) == 1
        and cold_f[0]["res"] >= 7
        and cold_f[0]["unp"] == 0
    )
    return ok_r, f"reopen={(reopen_s['scr'], reopen_s['pos'])}, cold={(cold_s['scr'], cold_s['pos'])}, files={cold_f}"


def t4_06(w: Path) -> Tuple[bool, str]:
    """Synced .cwx Book & Lyrics Toggle Journey."""
    img = w / "t4_06.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/audiobooks/Stevenson/Jekyll Hyde", "01.wav", ec.build_pcm_wav(8.0))
    b.write_bytes("/audiobooks/Stevenson/Jekyll Hyde", "01.cwx", ec.build_cwx1([(0, 1000, 0, 1, "Chapter"), (1000, 2000, 0, 0, "One")], duration_ms=8000))
    ec.PROBES.get_m2_struct_probe()
    ec.PROBES.get_player_m4_probe()
    evs = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _press_seq("ENTER", 2900)
        + ["snap:cwx0@3100"]
        + _hold_seq("ENTER", 3200, 550) + ["snap:std@3850"]
        + _hold_seq("ENTER", 4000, 550) + ["snap:cwx1@4650"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=4800)
    s0, s1, s2 = sim["snaps"]
    ok = (
        all(s["scr"] == 4 and s["pstate"] == 0 for s in (s0, s1, s2))
        and s0["is_tr_screen"] == 1 and s1["is_tr_screen"] == 0 and s2["is_tr_screen"] == 1
        and s0["player_hide_cwx"] == 0 and s1["player_hide_cwx"] == 1 and s2["player_hide_cwx"] == 0
        and "Jekyll Hyde" in s1["play_bar_l"]
    )
    return ok, f"snaps={[(s['scr'], s['pstate'], s['is_tr_screen'], s['player_hide_cwx'], s['play_bar_l']) for s in sim['snaps']]}"


def t4_07(w: Path) -> Tuple[bool, str]:
    """Multilingual Non-ASCII Library & Long Chapter Stress (RU persisted in unified fw_sim)."""
    img = w / "t4_07.img"
    b = ec.ExfatImageBuilder(img, size_mb=40)
    wav = ec.build_pcm_wav(0.5)
    wav_ch1 = ec.build_pcm_wav(2.0)
    long_wav = ec.build_ima_adpcm_wav(3665.0)
    b.write_bytes("/audiobooks/Лев Толстой/Война и мир", "001.wav", wav_ch1)
    for i in range(2, 136):
        b.write_bytes("/audiobooks/Лев Толстой/Война и мир", f"{i:03d}.wav", long_wav if i == 6 else wav)
    b.write_bytes("/music/Chœur/Rehearsal", "01_Écho.wav", wav)
    ap = ec.PROBES.get_apmem_probe()
    ec.run_json_cmd([str(ap), "save_summary", str(img), "/audiobooks/Лев Толстой/Война и мир", "135", "0", "1"])
    ec.run_json_cmd([str(ap), "save_load_pos", str(img), "/audiobooks/Лев Толстой/Война и мир", "001.wav", str(len(wav_ch1)), "1"])
    ec.run_json_cmd([str(ap), "save_load_pos", str(img), "/audiobooks/Лев Толстой/Война и мир", "006.wav", str(len(long_wav)), "3605"])
    ec.run_json_cmd([str(ec.PROBES.get_persist_probe()), "save_settings_and_loc", str(img), "17"])
    ec.PROBES.get_m2_struct_probe()
    p_ex = ec.PROBES.get_exfat_probe()
    authors = [e["name"] for e in ec.run_json_cmd([str(p_ex), "list", str(img), "/audiobooks"])]
    sim = ec.run_fw_sim(
        img,
        events=_press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + _press_seq("ENTER", 2600) + _press_seq("ENTER", 2700) + _press_seq("VOL_DOWN", 2900) + ["snap:ch@3100"],
        end_ms=3250,
    )
    s_ch = sim["snaps"][0]
    bar_l_end = s_ch["bar_l_x"] + min(s_ch["bar_l_w"], s_ch["bar_l_obj_w"])
    right_lim = min(s_ch["clk_x"], s_ch["hp_x"]) if s_ch["hp_x"] > 0 else s_ch["clk_x"]
    clk_hp_ok = (s_ch["hp_x"] == 0) or ((s_ch["clk_x"] + s_ch["clk_tw"]) <= s_ch["hp_x"]) or ((s_ch["hp_x"] + s_ch["hp_w"]) <= s_ch["clk_x"])
    ok = (
        "Лев Толстой" in authors
        and s_ch["scr"] == 3
        and s_ch["fc"] == 135
        and s_ch["sel"] == 5
        and s_ch["foot_w"] <= 154
        and "\u25b6" in s_ch["footer"]
        and bar_l_end <= s_ch["sub_x"]
        and (s_ch["sub_x"] + s_ch["sub_w"]) <= right_lim
        and clk_hp_ok
    )
    return ok, f"authors={authors}, fc={s_ch['fc']}, foot={s_ch['footer']!r}, foot_w={s_ch['foot_w']}, bar_l={s_ch['bar_l']!r}, sub_x={s_ch['sub_x']}"


def t4_08(w: Path) -> Tuple[bool, str]:
    """Live Background BT Sync Across 6-Tile Home via unified fw_sim (BT=1)."""
    img = w / "t4_08.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/record", "REC_0042.wav", wav)
    b.write_bytes("/audiobooks/Author/Book", "01.wav", wav)
    b.write_bytes("/music/Art/Alb", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()

    # Boot -> unsynced before 2500ms bt_xrec_start -> conn -> queue -> xfer_dn (unfocused) -> focus=5 -> xfer_dn -> xfer_up -> idle
    evs = (
        ["snap:unsync@2350"]
        + ["bt:conn@2600", "snap:conn@2750"]
        + ["bt:queue:2@2900", "snap:queue@3050"]
        + ["bt:xfer_dn:42@3200", "snap:dn_unf@3350"]
        + _press_seq("RIGHT", 3450, 50) + _press_seq("RIGHT", 3580, 50)
        + _press_seq("RIGHT", 3710, 50) + _press_seq("RIGHT", 3840, 50)
        + ["snap:dn_foc@4000"]
        + ["bt:xfer_up:50@4100", "snap:up_foc@4250"]
        + ["bt:idle@4350", "snap:idle@4650"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=4800, bt=True)
    snaps = {s["tag"]: s for s in sim["snaps"]}

    for tag in ("unsync", "conn", "queue", "dn_unf", "dn_foc", "up_foc", "idle"):
        s = snaps[tag]
        if s["vis_n"] != 6 or s["scr"] != 0:
            return False, f"{tag}: scr={s['scr']}, vis_n={s['vis_n']}"

    def _chk_pip(s: Dict[str, Any], col: int) -> bool:
        st = s["sync_tile"]
        sp = s["sync_pip"]
        return (
            sp["vis"] == 1 and sp["w"] == 4 and sp["h"] == 4
            and (sp["x"] - st["x"]) == (st["w"] - 6) and (sp["y"] - st["y"]) == 2
            and sp["col"] == col and sp["fb_px"] > 0
        )

    def _chk_bar(s: Dict[str, Any], col: int, foc: bool, want_val: int) -> bool:
        st = s["sync_tile"]
        sb = s["sync_bar"]
        want_y = 21 if foc else 23
        total_px = sb["w"] * sb["h"]
        return (
            sb["vis"] == 1 and sb["w"] == 16 and sb["h"] == 2
            and (sb["x"] - st["x"]) == 4 and (sb["y"] - st["y"]) == want_y
            and sb["ind_col"] == col
            and sb.get("val") == want_val
            and 10 <= sb["fb_px"] <= 20
        )

    ok = (
        snaps["unsync"]["bt_unsynced_count"] >= 1
        and _chk_pip(snaps["unsync"], ec.UI_COL_AMBER)
        and snaps["conn"]["bt_bg_state"] == 1
        and _chk_pip(snaps["conn"], ec.UI_COL_TEXT)
        and "connecting" in snaps["conn"]["home_d1"][5].lower()
        and snaps["queue"]["bt_bg_state"] == 3 and snaps["queue"]["bt_sync_pending"] == 2
        and _chk_pip(snaps["queue"], ec.UI_COL_TEXT)
        and "transcribing" in snaps["queue"]["home_d1"][5].lower()
        and snaps["dn_unf"]["focus"] != 5 and snaps["dn_unf"]["bt_bg_state"] == 2
        and _chk_bar(snaps["dn_unf"], ec.UI_COL_PROGRESS, foc=False, want_val=42)
        and "REC_0042" in snaps["dn_unf"]["home_d1"][5]
        and snaps["dn_foc"]["focus"] == 5 and snaps["dn_foc"]["bt_bg_state"] == 2
        and _chk_bar(snaps["dn_foc"], ec.UI_COL_PROGRESS, foc=True, want_val=42)
        and snaps["up_foc"]["focus"] == 5 and snaps["up_foc"]["bt_xfer_up"] == 1
        and _chk_bar(snaps["up_foc"], ec.UI_COL_PROGRESS, foc=True, want_val=50)
        and snaps["up_foc"]["sync_bar"]["fb_px"] > snaps["dn_foc"]["sync_bar"]["fb_px"]
        and snaps["idle"]["bt_bg_state"] == 0
        and snaps["idle"]["sync_bar"]["vis"] == 0 and snaps["idle"]["sync_pip"]["vis"] == 0
        and "Zirmeto_1D" in snaps["idle"]["home_d1"][5]
    )
    return ok, f"states={ {k: (v['bt_bg_state'], v['sync_bar']['vis'], v['sync_pip']['vis'], v['home_d1'][5]) for k, v in snaps.items()} }"


def t4_09(w: Path) -> Tuple[bool, str]:
    """Single-Image Recording + Resume Save -> MUSB SCSI READ(10)/WRITE(10) -> Remount Parity."""
    img = w / "t4_09.img"
    out_img = w / "t4_09_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    wav_book = ec.build_pcm_wav(10.0, freq_hz=440)
    wav_music = ec.build_pcm_wav(2.0, freq_hz=660)
    b.write_bytes("/audiobooks/Author/Book", "01.wav", wav_book)
    b.mkdir("/music/Art/Alb")
    music_in = w / "host_music_01.wav"
    music_in.write_bytes(wav_music)
    msc_rec = w / "msc_REC_0001.wav"
    ec.PROBES.get_m2_struct_probe()

    # 1) Record REC_0001.wav -> BACK from UI_SCR_SAVED -> navigate Books -> Book -> play 01.wav >=3s -> pause -> BACK -> snap:pre_msc
    # 2) VBUS -> MUSB MSC READ(10) REC_0001.wav & WRITE(10) /music/Art/Alb/01.wav -> BACK 700ms -> VBUS=0 -> snap:after
    evs = (
        ["rec:1@2250", "rec:0@3550"]
        + _press_seq("BACK", 3750)
        + _press_seq("RIGHT", 3950)
        + _press_seq("ENTER", 4150)
        + _press_seq("ENTER", 4250) + _press_seq("ENTER", 4350)
        + _press_seq("ENTER", 4550)
        + _press_seq("ENTER", 7750)
        + _press_seq("BACK", 7950)
        + ["snap:pre_msc@8150", "vbus:1@8250"]
        + [f"msc_read:/record/REC_0001.wav|{msc_rec}@8650"]
        + [f"msc_write:/music/Art/Alb|01.wav|{music_in}@8900"]
        + _hold_seq("BACK", 9150, 700)
        + ["vbus:0@9950", "snap:after@10500"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=10700, out_img=out_img, timeout=90.0)
    rc_f, _, err_f = ec.fsck_exfat(out_img)
    ex_bin = ec.PROBES.get_exfat_probe()
    out_rec = w / "out_REC_0001.wav"
    ec.run_json_cmd([str(ex_bin), "read", str(out_img), "/record/REC_0001.wav", str(out_rec)])
    sha_ok = (
        msc_rec.is_file()
        and out_rec.is_file()
        and msc_rec.stat().st_size > 1024
        and hashlib.sha256(out_rec.read_bytes()).hexdigest() == hashlib.sha256(msc_rec.read_bytes()).hexdigest()
    )
    out_mus = w / "out_music_01.wav"
    ec.run_json_cmd([str(ex_bin), "read", str(out_img), "/music/Art/Alb/01.wav", str(out_mus)])
    mus_ok = out_mus.is_file() and hashlib.sha256(out_mus.read_bytes()).hexdigest() == hashlib.sha256(wav_music).hexdigest()
    loc_out = w / "t4_09_loc.bin"
    ec.run_json_cmd([str(ex_bin), "read", str(out_img), "/cassini/last_loc.bin", str(loc_out)])
    ofl2 = ec.parse_ofl2(loc_out.read_bytes()) if loc_out.exists() else {}
    snaps = {s["tag"]: s for s in sim["snaps"]}
    s_pre, s_aft = snaps["pre_msc"], snaps["after"]
    ok = (
        rc_f == 0
        and sha_ok
        and mus_ok
        and sim.get("usb_tx_bytes", 0) > 0
        and sim.get("usb_rx_bytes", 0) > 0
        and ofl2.get("crc_ok") is True
        and ofl2.get("active_lib") == 1
        and ofl2.get("libs", [{}])[1].get("dir") == "/audiobooks/Author/Book"
        and ofl2.get("libs", [{}])[1].get("filename") == "01.wav"
        and ofl2.get("libs", [{}])[1].get("resume_sec", 0) >= 2
        and s_pre["books"] == 1 and s_aft["books"] == 1
        and s_aft["music"] >= 1 and s_aft["has_last"] == 1
    )
    return ok, (
        f"fsck={rc_f} {err_f}, sha={sha_ok}, mus={mus_ok}, usb_tx={sim.get('usb_tx_bytes')}, usb_rx={sim.get('usb_rx_bytes')}, "
        f"ofl2={ofl2.get('active_lib')}/{ofl2.get('libs',[None,None])[1]}, aft={(s_aft['books'],s_aft['music'],s_aft['has_last'])}"
    )


def t4_10(w: Path) -> Tuple[bool, str]:
    """SD Removal Fault & Recovery."""
    img = w / "t4_10.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(1.0)
    b.write_bytes("/audiobooks/Author/Book", "01.wav", wav)
    b.write_bytes("/music/Art/Alb", "01.wav", wav)
    ec.PROBES.get_m2_struct_probe()
    # Start mounted (6 tiles on Home) -> drop SD -> enter Books (triggers real SD I/O) -> BACK to Home
    # before snap:fault (scr==0) -> reinsert SD -> wait >10s SD re-probe -> snap:recov on Home (scr==0).
    evs = (
        ["snap:ok0@2300", "sd:0@2400"]
        + _press_seq("RIGHT", 2500)
        + _press_seq("ENTER", 2700)
        + _press_seq("BACK", 2900)
        + ["snap:fault@3100", "sd:1@3200", "snap:recov@13500"]
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=13700)
    sn = {s["tag"]: s for s in sim["snaps"]}
    ok = (
        sn["ok0"]["scr"] == 0 and sn["ok0"]["sd_ok"] == 1 and sn["ok0"]["vis_n"] == 6
        and sn["fault"]["scr"] == 0 and sn["fault"]["sd_ok"] == 0 and sn["fault"]["vis_n"] == 4
        and sn["recov"]["scr"] == 0 and sn["recov"]["sd_ok"] == 1 and sn["recov"]["vis_n"] == 6
    )
    return ok, f"snaps={ {k:(v['scr'],v['sd_ok'],v['vis_n']) for k,v in sn.items()} }"


def t4_11(w: Path) -> Tuple[bool, str]:
    """Legacy OFL1 Firmware Upgrade Migration."""
    img = w / "t4_11.img"
    out_img = w / "t4_11_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(10.0)
    b.write_bytes("/audiobooks/Jekyll Hyde", "03.wav", wav)
    b.write_bytes("/cassini", "last_loc.bin", ec.build_ofl1(1, 420, "03.wav", "/audiobooks/Jekyll Hyde"))
    ec.PROBES.get_m2_struct_probe()
    evs = (
        ["snap:home@2300"]
        + _press_seq("RIGHT", 2400) + _press_seq("ENTER", 2600) + ["snap:books@2800"]
        + _press_seq("ENTER", 2900) + ["snap:flat@3020"] + _press_seq("ENTER", 3040) + _press_seq("ENTER", 3150) + _press_seq("BACK", 3400)
    )
    sim = ec.run_fw_sim(img, events=evs, end_ms=3700, out_img=out_img)
    ec.run_json_cmd([str(ec.PROBES.get_exfat_probe()), "read", str(out_img), "/cassini/last_loc.bin", str(w / "loc.bin")], check=False)
    raw = (w / "loc.bin").read_bytes() if (w / "loc.bin").exists() else b""
    ofl2 = ec.parse_ofl2(raw) if len(raw) == 720 else {}
    sb = sim["snaps"][1]
    ok = "other" in sb["rows"][0]["n"].lower() and "Jekyll Hyde" in sim["snaps"][2]["rows"][0]["n"] and ofl2.get("version") == 2 and ofl2.get("crc_ok") is True
    return ok, f"books_rows={sb['rows']}, ofl2_ver={ofl2.get('version')}"


def t4_12(w: Path) -> Tuple[bool, str]:
    """Full Build, Memory Guard, 32-bit Millis Rollover, & WASM/Host Parity."""
    # Run open_fw test-host & test-host-san into per-run isolated workdir w
    bdir = w / "t4_12_host"
    bdir.mkdir(parents=True, exist_ok=True)
    r_th = subprocess.run(
        ["make", "-C", str(ec.OPEN_FW_DIR), "test-host", f"BUILD_DIR={bdir}"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=300.0,
    )
    if r_th.returncode != 0:
        return False, f"test-host failed: {(r_th.stdout + r_th.stderr)[-300:]}"

    bdir_san = w / "t4_12_host_san"
    bdir_san.mkdir(parents=True, exist_ok=True)
    san_env = os.environ.copy()
    san_env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
    r_ths = subprocess.run(
        ["make", "-C", str(ec.OPEN_FW_DIR), "test-host-san", f"BUILD_DIR={bdir_san}"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=300.0, env=san_env,
    )
    if r_ths.returncode != 0 or any(m in r_ths.stderr for m in ec._SANITIZER_STDERR_MARKERS):
        return False, f"test-host-san failed: {(r_ths.stdout + r_ths.stderr)[-300:]}"

    r_tt = subprocess.run(
        ["python3", str(ec.REPO_ROOT / "tools" / "test_tools.py")],
        cwd=str(ec.REPO_ROOT), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=120.0,
    )
    if r_tt.returncode != 0:
        return False, f"test_tools failed: {r_tt.stderr[-200:]}"

    lld, wasm_ld = ec.find_arm_and_wasm_linkers()
    if not lld or not wasm_ld:
        return False, f"missing required linkers: ld.lld={lld}, wasm-ld={wasm_ld}"

    elf_msgs: List[str] = []
    for bt in (1, 0):
        adir = w / f"t4_12_arm_bt{bt}"
        ra = subprocess.run(
            ["make", "-C", str(ec.OPEN_FW_DIR), f"BT={bt}", f"LLD={lld}", f"BUILD_DIR={adir}", f"{adir}/open_fw.elf"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=300.0,
        )
        if ra.returncode != 0:
            return False, f"ARM BT={bt} failed: {ra.stderr[-200:]}"
        ok_e, msg_e = ec.check_elf_bss_hi(adir / "open_fw.elf", bt=bt)
        if not ok_e:
            return False, f"ARM BT={bt}: {msg_e}"
        elf_msgs.append(f"BT={bt}: {msg_e}")

    wout = w / "t4_12_openfw.wasm"
    rw = subprocess.run(
        ["make", "-C", str(ec.OPEN_FW_DIR), "wasm", f"WASM_LD={wasm_ld}", f"WASM_OUT={wout}", f"BUILD_DIR={w / 't4_12_w'}"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=300.0,
    )
    if rw.returncode != 0:
        return False, f"wasm build failed: {rw.stderr[-200:]}"
    ok_w, msg_w = ec.check_wasm_binary(wout)
    if not ok_w:
        return False, f"WASM check failed: {msg_w}"
    ok_p, msg_p = ec.run_wasm_trace_parity(wout, w)
    if not ok_p:
        return False, f"WASM parity failed: {msg_p}"

    # Verify 32-bit millis() wrap rollover (0xFFFFFFFF -> 0) DURING BOTH active capture and active playback + DMAC NVIC 0x00
    roll_img = w / "t4_12_roll.img"
    rb = ec.ExfatImageBuilder(roll_img, size_mb=8)
    rb.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(3.0))

    # Run 1: recording starts at elapsed 2300ms, wraps at elapsed 2550ms (start_ms = 0x100000000 - 2550), finishes at 3100ms
    start_rec = (0x100000000 - 2550) & 0xFFFFFFFF
    roll_rec_out = w / "t4_12_roll_rec.img"
    sim_rec_roll = ec.run_fw_sim(
        roll_img,
        events=["rec:1@2300", "snap:rec_pre@2450", "snap:rec_post@2950", "rec:0@3100"],
        end_ms=3300,
        out_img=roll_rec_out,
        start_ms=start_rec,
    )
    rec_fnd = ec.run_json_cmd([str(ec.PROBES.get_exfat_probe()), "find", str(roll_rec_out), "/record/REC_0002.wav"])
    if (
        sim_rec_roll["start_ms"] != start_rec
        or sim_rec_roll["elapsed_ms"] < 3300
        or sim_rec_roll["nvic_adc_rx_prio"] != 0
        or sim_rec_roll["sd_writes"] == 0
        or rec_fnd.get("rc") != 0
        or rec_fnd.get("size", 0) <= 4096
        or sim_rec_roll["snaps"][0]["scr"] != 1
        or sim_rec_roll["snaps"][1]["scr"] != 1
    ):
        return False, f"rec rollover/NVIC check failed: sim={sim_rec_roll}, rec_fnd={rec_fnd}"

    # Run 2: playback starts at elapsed 2700ms, wraps at elapsed 3200ms (start_ms = 0x100000000 - 3200), continues to 3700ms
    start_play = (0x100000000 - 3200) & 0xFFFFFFFF
    sim_play_roll = ec.run_fw_sim(
        roll_img,
        events=_press_seq("ENTER", 2300) + _press_seq("ENTER", 2600) + ["snap:pre@3000", "snap:post@3600"],
        end_ms=3750,
        start_ms=start_play,
    )
    if (
        sim_play_roll["start_ms"] != start_play
        or sim_play_roll["elapsed_ms"] < 3750
        or sim_play_roll["nvic_dac_tx_prio"] != 0
        or sim_play_roll["snaps"][0]["scr"] != 4
        or sim_play_roll["snaps"][1]["scr"] != 4
        or sim_play_roll["snaps"][0]["pstate"] != 0
        or sim_play_roll["snaps"][1]["pstate"] != 0
        or sim_play_roll["snaps"][1]["reads"] <= sim_play_roll["snaps"][0]["reads"]
    ):
        return False, f"play rollover/NVIC check failed: {sim_play_roll}"

    return True, (
        f"test-host + test-host-san + test_tools PASS; rollover_nvic=(0,0); "
        f"ELF=({'; '.join(elf_msgs)}); WASM=({msg_w}; {msg_p})"
    )


def _settings_screen_never() -> bytes:
    """/cassini/settings.bin (OFC1 v1) with the screen kept on (screen_off_idx 4): the simulator has no power key to
    wake a screen that went off, and the scenario presses keys minutes after the last one."""
    body = struct.pack(
        "<IHBB10B2sI32s6s", 0x3143464F, 1, 0, 0,
        0, 20, 1, 2, 0, 3, 4, 0, 18, 18,   # lang, mic_gain, sound_mode, channels, vor, brightness, screen_off=4 (never)
        b"\x00\x00", 0, b"\x00" * 32, b"\x00" * 6,
    )
    return body + struct.pack("<H", ec.crc16_ccitt_false(body))


def t4_13(w: Path) -> Tuple[bool, str]:
    """With a bonded phone out of range, the headphones power key owns the radio."""
    img = w / "t4_13.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(1.0))
    open_headphones = (
        ["snap:queued@2800"]
        + _press_seq("RIGHT", 3000) + _press_seq("RIGHT", 3200)  # Files -> Setup -> Sync
        + _press_seq("ENTER", 3400) + _press_seq("RIGHT", 3700) + _press_seq("ENTER", 3900)
        + ["snap:menu@4250"] + _press_seq("RIGHT", 4300) + _press_seq("ENTER", 4500) + ["snap:on@4850"]
        + _press_seq("BACK", 5000)
    )
    # Open Headphones, power it on, choose Paired and select the second
    # address. The simulator connects only for that address.
    pick = (["bt:hp_out:1@1"] + open_headphones[:-2]
            + _press_seq("RIGHT", 5100) + _press_seq("RIGHT", 5300) + _press_seq("ENTER", 5500)
            + _press_seq("RIGHT", 5800) + _press_seq("ENTER", 6000) + ["snap:picked@6350"])
    chosen = ec.run_fw_sim(img, events=pick, end_ms=6500, bt=True)["snaps"][-1]
    if not chosen["hp_link"]:
        return False, f"Paired did not select the second headset: {chosen['scr']}/{chosen['hp_on']}"
    events = (
        open_headphones + ["snap:waiting@12000"]
        + _press_seq("LEFT", 12200) + _press_seq("LEFT", 12400)  # Sync -> Setup -> Files
        + _press_seq("ENTER", 12600) + _press_seq("ENTER", 12900) + ["snap:playing@13200"]
        + _press_seq("BACK", 13400) + _press_seq("BACK", 13700)
        + _press_seq("RIGHT", 14000) + _press_seq("RIGHT", 14200)
        + _press_seq("ENTER", 14400) + _press_seq("ENTER", 14700)  # active headset preselected
        + _press_seq("ENTER", 15000) + ["snap:off@15300"]
        + _press_seq("BACK", 15500) + ["snap:resumed@16100"]
    )
    sim = ec.run_fw_sim(img, events=events, end_ms=16300, bt=True)
    snaps = {s["tag"]: s for s in sim["snaps"]}
    owners = {tag: (s["hp_on"], s["phone_on"]) for tag, s in snaps.items()}
    # The headset drops its link after 34.5 s connected: headphones mode keeps its 3 min reconnect window from the
    # loss (not from the last key), then ends and the queued sync starts.
    long_link = ec.run_fw_sim(
        img, events=open_headphones + ["bt:hp_link:1@5500", "bt:hp_link:0@40000", "snap:lost@41000",
                                       "snap:window@150000", "snap:expired@223000"],
        end_ms=223500, bt=True,
    )
    for s in long_link["snaps"][-3:]:
        owners["link_" + s["tag"]] = (s["hp_on"], s["phone_on"])
    # The headset stays connected and idle on Home (player closed) while a sync is queued: after 60 s quiet it is
    # released and the sync starts (owner test 2026-12-02: a recording played on the headset never synced while the
    # headset stayed on; before, headphones mode held the radio for as long as the headset was connected).
    held = ec.run_fw_sim(
        img, events=open_headphones + ["bt:hp_link:1@5500", "snap:held@60000", "snap:yielded@70000"],
        end_ms=70500, bt=True,
    )
    for s in held["snaps"][-2:]:
        owners["idle_" + s["tag"]] = (s["hp_on"], s["phone_on"])
    # The phone is away (review 2026-12-02): the first release (65 s) leads to a 75 s round that does not reach it.
    # The user turns the headset on again (Headphones on, 160 s) and leaves it idle on Home; the sync's retry (260 s)
    # queues it again, but the headset is not released again within the failed-sync interval (20 min on battery from
    # the failed round's end): before, it was dropped after every quiet minute and the absent phone paged each time.
    # Once the interval has passed it is released once more (1341 s: the slow retry's own pace).
    away_img = w / "t4_13_away.img"
    ba = ec.ExfatImageBuilder(away_img, size_mb=8)
    ba.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(1.0))
    ba.write_bytes("/cassini", "settings.bin", _settings_screen_never())
    hp_on_again = (
        _press_seq("ENTER", 160000) + _press_seq("RIGHT", 160500) + _press_seq("ENTER", 161000)
        + _press_seq("RIGHT", 161500) + _press_seq("ENTER", 162000) + ["bt:hp_link:1@163000"]
        + _press_seq("BACK", 164000)
    )
    away = ec.run_fw_sim(
        away_img,
        events=open_headphones + ["bt:auto_off:0@1", "bt:hp_link:1@5500", "snap:yielded@70000",
                                  "snap:failed@150000"] + hp_on_again
        + ["snap:again@166000", "snap:retry@270000", "snap:quiet@600000", "snap:interval@1330000",
           "snap:released@1350000"],
        end_ms=1351000, bt=True, timeout=600.0,
    )
    for s in away["snaps"][-7:]:
        owners["away_" + s["tag"]] = (s["hp_on"], s["phone_on"])
    away_starts = [t // 1000 for t in away["bt_starts"]]
    owners["away_starts"] = away_starts
    ok_away = len(away_starts) == 3 and away_starts[1] == 65 and 1340 <= away_starts[2] <= 1343
    # The phone is away and the user cuts the round short (integration review 2026-12-02): the release at 65 s starts
    # a round that pages the absent phone (+0.2 s, +15 s); at 95 s PLAY stops it ("entering player"), the auto-connect
    # brings the headset back and the file plays on it. The player's exit queues the sync again, but the round that was
    # cut short counts as one that did not reach the phone: the headset stays through the next quiet minute and
    # beyond. Before, only a round that ran its full 75 s recorded that, so the headset was released again at ~161 s
    # (after every listening break of 80 to 155 s).
    play_break = (
        _press_seq("LEFT", 95000) + _press_seq("LEFT", 95200)  # Sync -> Setup -> Files
        + _press_seq("ENTER", 95400) + _press_seq("ENTER", 95700) + ["bt:hp_link:1@96500", "snap:playing@98000"]
        + _press_seq("BACK", 100000) + _press_seq("BACK", 100300)
    )
    brk = ec.run_fw_sim(
        away_img,
        events=open_headphones + ["bt:auto_off:0@1", "bt:hp_out:1@1", "bt:hp_link:1@5500", "snap:yielded@70000",
                                  "snap:round@90000"]
        + play_break + ["snap:quiet@170000", "snap:held@230000"],
        end_ms=230500, bt=True, timeout=300.0,
    )
    for s in brk["snaps"][-5:]:
        owners["break_" + s["tag"]] = (s["hp_on"], s["phone_on"])
    brk_snaps = {s["tag"]: s for s in brk["snaps"]}
    brk_starts = [t // 1000 for t in brk["bt_starts"]]
    brk_round_pokes = [p for p in brk["bt_pokes"] if 65000 <= p < 95000]
    owners["break_starts"] = brk_starts
    ok_break = (
        len(brk_starts) == 2 and brk_starts[1] == 65 and len(brk_round_pokes) >= 2
        and brk_snaps["playing"]["scr"] == 4
    )
    return ok_away and ok_break and snaps["playing"]["scr"] == 4 and owners == {
        "queued": (0, 1), "menu": (0, 1), "on": (1, 0), "waiting": (1, 0),
        "playing": (1, 0), "off": (0, 0), "resumed": (0, 1),
        "link_lost": (1, 0), "link_window": (1, 0), "link_expired": (0, 1),
        "idle_held": (1, 0), "idle_yielded": (0, 1),
        "away_yielded": (0, 1), "away_failed": (0, 0), "away_again": (1, 0), "away_retry": (1, 0),
        "away_quiet": (1, 0), "away_interval": (1, 0), "away_released": (0, 1),
        "away_starts": away_starts,
        "break_yielded": (0, 1), "break_round": (0, 1), "break_playing": (1, 0), "break_quiet": (1, 0),
        "break_held": (1, 0), "break_starts": brk_starts,
    }, str(owners)


def _phone_absent_run(w: Path, tag: str, first_events: List[str], end_s: int) -> Dict[str, Any]:
    """A recording is saved (REC 3..7 s) and the bonded phone never answers: the radio duty of the recorder."""
    img = w / f"{tag}.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(1.0))
    return ec.run_fw_sim(img, events=first_events + ["rec:1@3000", "rec:0@7000"], end_ms=end_s * 1000, bt=True)


def t4_21(w: Path) -> Tuple[bool, str]:
    """A saved recording and a phone out of range: the recorder keeps trying, slowly, never at the battery's cost."""
    # The three quick sessions (75 s each: after the recording, +2 min, +5 min) end at 652 s. Before the slow retry
    # existed nothing followed them until the next recording or a screen wake.
    quick_end_s = 652

    # 1. On a charger (power only, no USB host): one session every 5 minutes, for as long as it takes.
    chg = _phone_absent_run(w, "t4_21_chg", ["vbus:2@100"], 1500)
    chg_starts = [t // 1000 for t in chg["bt_starts"]]
    ok_chg = (
        not chg["powered_off"] and len(chg_starts) == 5
        and quick_end_s + 300 <= chg_starts[3] <= quick_end_s + 302
        and chg_starts[4] - chg_starts[3] == 375
        and all(e - s <= 76_000 for s, e in zip(chg["bt_starts"][1:], chg["bt_stops"][1:]))
    )

    # 2. On battery with auto power-off "Never": one session every 20 minutes (75 s of radio in 21 min).
    nev = _phone_absent_run(w, "t4_21_never", ["bt:auto_off:0@1"], 3300)
    nev_starts = [t // 1000 for t in nev["bt_starts"]]
    ok_nev = (
        not nev["powered_off"] and len(nev_starts) == 5
        and quick_end_s + 1200 <= nev_starts[3] <= quick_end_s + 1202
        and nev_starts[4] - nev_starts[3] == 1275
    )

    # 3. On battery with auto power-off (the longest choice, 15 min): the recorder powers off 15 min after the last
    #    quick session, before the first slow retry. The retry never keeps a recorder on that would be off.
    off = _phone_absent_run(w, "t4_21_off15", ["bt:auto_off:3@1"], 3300)
    ok_off = (
        off["powered_off"] == 1 and len(off["bt_starts"]) == 3
        and (quick_end_s + 900) * 1000 <= off["elapsed_ms"] < (quick_end_s + 905) * 1000
    )

    # 4. The default (5 min): unchanged, off before the third quick session.
    dfl = _phone_absent_run(w, "t4_21_off5", [], 3300)
    ok_dfl = dfl["powered_off"] == 1 and len(dfl["bt_starts"]) == 2 and dfl["elapsed_ms"] < 600_000

    return (ok_chg and ok_nev and ok_off and ok_dfl), (
        f"charger={chg_starts} never={nev_starts} off15={[t // 1000 for t in off['bt_starts']]}@{off['elapsed_ms']}"
        f" off5={[t // 1000 for t in dfl['bt_starts']]}@{dfl['elapsed_ms']}"
    )


def t4_22(w: Path) -> Tuple[bool, str]:
    """A Bluetooth fault parked during a recording is recovered after the recording, not at the next power-off."""
    img = w / "t4_22.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(1.0))
    # REC 3..9 s on the Home loop; the session faults at 5 s and is parked (silenced, no reboot: the recording first).
    out = w / "t4_22_out.img"
    sim = ec.run_fw_sim(
        img, events=["rec:1@3000", "bt:park:1@5000", "snap:parked@8500", "rec:0@9000", "snap:settle@12000"],
        end_ms=20000, out_img=out, bt=True,
    )
    snaps = {s["tag"]: s for s in sim["snaps"]}
    hard = sim["bt_hard_paths"]
    # While the recording runs nothing reboots. The deferred hard path follows once the recorder has been idle with
    # the REC switch off for 5 s, after a 1.5 s message (the firmware reboots there, the run ends; that boot may
    # start Bluetooth: fault record 0xB3, not 0xB1).
    ok = (
        snaps["parked"]["phone_on"] == 0 and len(hard) == 1 and 15000 <= hard[0] <= 17000 and sim["rebooted"] == 1
        and snaps["settle"]["t"] == 12000
    )
    # SD:/cassini/bt.log holds the faulted session up to the restart: flushed just before the reboot (the next boot
    # appends only what came after that)
    btlog = _read_sd_file(w, out, "/cassini/bt.log", "t4_22_btlog")
    fs_rc, _, _ = ec.fsck_exfat(out)
    log_ok = (
        b"BT parked (fault while recording), reason 9 (sim)" in btlog
        and b"BT parked: recorder idle, restart to recover Bluetooth" in btlog and fs_rc == 0
    )
    return ok and log_ok, (
        f"hard_paths={hard} parked_on={snaps['parked']['phone_on']} rebooted={sim['rebooted']}"
        f" btlog={len(btlog)} restart_line={b'restart to recover' in btlog} fsck={fs_rc}"
    )


def t4_23(w: Path) -> Tuple[bool, str]:
    """A recording made right after a completed sync: radio on for it, the phone paged again when it is saved."""
    img = w / "t4_23.img"
    out = w / "t4_23_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_0042.wav", ec.build_pcm_wav(1.0))
    # Boot: one recording waits. The phone connects, reports +XREC:SYNC,0 (bt:queue:0) and the session ends by itself
    # (4 s of idle link). 6 s later a 40 s recording; the phone stays silent from then on.
    events = [
        "bt:conn@3000", "bt:queue:0@4000", "snap:done@12000",
        "rec:1@18000", "snap:rec@40000", "rec:0@58000", "snap:saved@60000", "snap:late@140000",
    ]
    sim = ec.run_fw_sim(img, events=events, end_ms=141000, out_img=out, bt=True, vbat_mv=4020)
    snaps = {s["tag"]: s for s in sim["snaps"]}
    starts, stops, pokes = sim["bt_starts"], sim["bt_stops"], sim["bt_pokes"]
    rec_pokes = [p for p in pokes if 18000 <= p < 58000]
    saved_pokes = [p for p in pokes if p >= 58000]
    ok = (
        # the completed sync turned the radio off
        snaps["done"]["phone_on"] == 0 and len(stops) >= 1 and stops[0] < 12000
        # the recording turns it on again at once and keeps it on; the phone is paged during the recording
        and len(starts) == 2 and 18000 <= starts[1] <= 18400   # the REC switch is debounced
        and snaps["rec"]["phone_on"] == 1 and len(rec_pokes) == 3
        # saved: paged again within a second, then at +15 s and +38 s, and the session waits its 75 s for the phone
        and snaps["saved"]["phone_on"] == 1 and len(saved_pokes) == 3 and 58000 <= saved_pokes[0] <= 58400
        and 72900 <= saved_pokes[1] <= 73500 and 95900 <= saved_pokes[2] <= 96500
        and len(stops) == 2 and 132900 <= stops[1] <= 133300 and snaps["late"]["phone_on"] == 0
    )
    # every session of the boot is in SD:/cassini/bt.log (the 4 KiB ring alone is overwritten by the next one)
    raw = out.read_bytes()
    fs_rc, _, _ = ec.fsck_exfat(out)
    log_ok = (
        raw.count(b"--- BT LOG ") >= 2 and b"BT bg sync stop: sync complete (SYNC,0)" in raw
        and b"BT bg sync stop: phone not in range (75 s)" in raw and fs_rc == 0
    )
    return ok and log_ok, (
        f"starts={starts} stops={stops} pokes={pokes} log_blocks={raw.count(b'--- BT LOG ')} fsck={fs_rc}"
    )


def t4_24(w: Path) -> Tuple[bool, str]:
    """The phone authenticates and then leaves the range before its +XREC:SYNC: the slow retry still comes."""
    img = w / "t4_24.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(1.0))
    # On a charger. REC 3..7 s; the app connects and authenticates at 12 s (LS, a GETS: no SYNC yet, it comes at the
    # end of the pass) and the link drops at 20 s, the phone at the edge of range. 20 s later the session ends
    # ("idle after legacy sync"); the recording still waits, so one session follows 5 min later.
    events = ["vbus:2@100", "rec:1@3000", "rec:0@7000", "bt:auth@12000", "bt:drop@20000"]
    sim = ec.run_fw_sim(img, events=events, end_ms=400000, bt=True)
    starts, stops = sim["bt_starts"], sim["bt_stops"]
    ok = (
        len(stops) >= 1 and 40000 <= stops[0] <= 41000
        and len(starts) == 2 and 300000 <= starts[1] - stops[0] <= 302000
    )
    return ok, f"starts={starts} stops={stops}"


def _read_sd_file(w: Path, img: Path, sd_path: str, tag: str) -> bytes:
    out = w / f"{tag}.bin"
    rr = ec.run_json_cmd([str(ec.PROBES.get_exfat_probe()), "read", str(img), sd_path, str(out)], check=False)
    return out.read_bytes() if rr.get("rc") == 0 and out.exists() else b""


def _wav_intact(raw: bytes, min_sec: float, max_sec: float) -> bool:
    """A finalised PCM WAV: RIFF and data sizes match the file, and the length fits the recording."""
    if len(raw) <= 44 or raw[0:4] != b"RIFF" or raw[8:12] != b"WAVE" or raw[36:40] != b"data":
        return False
    riff, = struct.unpack_from("<I", raw, 4)
    ch, rate = struct.unpack_from("<HI", raw, 22)
    data, = struct.unpack_from("<I", raw, 40)
    secs = data / float(rate * ch * 2) if rate and ch else 0.0
    return riff == len(raw) - 8 and data == len(raw) - 44 and min_sec <= secs <= max_sec


def t4_25(w: Path) -> Tuple[bool, str]:
    """Power-off while Bluetooth is parked (a fault during the recording): it powers off, with every save done."""
    img = w / "t4_25.img"
    out = w / "t4_25_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(1.0))
    # REC 3 s on; the session faults at 5 s and is parked; the power key is held at 8 s, the recording still running.
    # Before: bt_shutdown() took the deferred hard path (a reboot) in the middle of the power-off, before the state
    # save and exfat_sync(): the recorder restarted instead of turning off.
    sim = ec.run_fw_sim(img, events=["rec:1@3000", "bt:park:1@5000", "pwr:long@8000"], end_ms=12000,
                        out_img=out, bt=True)
    wav = _read_sd_file(w, out, "/record/REC_0002.wav", "t4_25_wav")
    loc = _read_sd_file(w, out, "/cassini/last_loc.bin", "t4_25_loc")
    ofl2 = ec.parse_ofl2(loc) if len(loc) == 720 else {}
    rec_lib = ofl2.get("libs", [{}])[0] if ofl2 else {}
    fs_rc, _, _ = ec.fsck_exfat(out)
    ok = (
        sim["powered_off"] == 1 and sim["rebooted"] == 0 and sim["bt_hard_paths"] == []
        and 8000 <= sim["elapsed_ms"] <= 9500
        and _wav_intact(wav, 4.0, 5.6)
        and ofl2.get("crc_ok") is True and rec_lib.get("filename") == "REC_0002.wav"   # the state save ran
        and fs_rc == 0
    )
    return ok, (
        f"powered_off={sim['powered_off']} rebooted={sim['rebooted']} hard={sim['bt_hard_paths']}"
        f" t={sim['elapsed_ms']} wav={len(wav)} loc={rec_lib} fsck={fs_rc}"
    )


def t4_26(w: Path) -> Tuple[bool, str]:
    """BT parked during a recording; REC off and on again a second later: the next note is recorded whole."""
    img = w / "t4_26.img"
    out = w / "t4_26_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(1.0))
    # REC 3..9 s (fault parked at 5 s), REC on again at 10 s for the next note, off at 20 s. Before: the reboot ran on
    # the first idle poll after 9 s, the REC-on edge at 10 s fell into the reboot, and the boot screen replaced Saved
    # without a word.
    sim = ec.run_fw_sim(img, events=["rec:1@3000", "bt:park:1@5000", "rec:0@9000", "rec:1@10000", "rec:0@20000"],
                        end_ms=40000, out_img=out, bt=True)
    hard = sim["bt_hard_paths"]
    first = _read_sd_file(w, out, "/record/REC_0002.wav", "t4_26_a")
    second = _read_sd_file(w, out, "/record/REC_0003.wav", "t4_26_b")
    fs_rc, _, _ = ec.fsck_exfat(out)
    ok = (
        sim["rebooted"] == 1 and len(hard) == 1 and 26000 <= hard[0] <= 28000
        and sim["reboot_toast"] == "Restarting Bluetooth"
        and _wav_intact(first, 5.0, 6.2) and _wav_intact(second, 9.0, 10.2) and fs_rc == 0
    )
    return ok, (
        f"hard={hard} rebooted={sim['rebooted']} toast={sim['reboot_toast']!r} first={len(first)}"
        f" second={len(second)} fsck={fs_rc}"
    )


def t4_27(w: Path) -> Tuple[bool, str]:
    """BT parked, then a low-battery stop with the REC switch still on: no reboot that would record again."""
    img = w / "t4_27.img"
    out = w / "t4_27_out.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(1.0))
    # REC on at 3 s, fault parked at 5 s, the battery falls below 3450 mV at 8 s: the recording stops, the switch stays
    # on. The unloaded battery recovers to 3500 mV (inside the 3450..3550 mV hysteresis band). Before: the deferred
    # reboot followed at once; it cleared the low-battery latch, the next boot saw the switch on and started a new
    # recording below the recovery voltage. Now the reboot waits for the switch to go off (here at 40 s).
    sim = ec.run_fw_sim(img, events=["rec:1@3000", "bt:park:1@5000", "vbat:3400@8000", "vbat:3500@9000",
                                     "snap:held@39000", "rec:0@40000"],
                        end_ms=60000, out_img=out, bt=True)
    hard = sim["bt_hard_paths"]
    snaps = {s["tag"]: s for s in sim["snaps"]}
    first = _read_sd_file(w, out, "/record/REC_0002.wav", "t4_27_a")
    extra = _read_sd_file(w, out, "/record/REC_0003.wav", "t4_27_b")
    ok = (
        len(hard) == 1 and 45000 <= hard[0] <= 48000 and sim["rebooted"] == 1
        and snaps["held"]["t"] == 39000
        and _wav_intact(first, 4.0, 5.6) and extra == b""
    )
    return ok, f"hard={hard} rebooted={sim['rebooted']} first={len(first)} extra={len(extra)}"


def t4_28(w: Path) -> Tuple[bool, str]:
    """A headset session parked by a fault during a recording: one deferred reboot, settled, never with REC on."""
    # Headphones on and connected (as in T4-13), REC on at 8 s: the session stays up (design 6.9). A BT fault at 10 s
    # parks the headset session (integration review 2026-12-02). Before, bt_hp_poll() took the deferred hard path on
    # the first home-loop pass after the recording stopped, outside bt_park_reboot_poll(): no settle wait, no REC
    # switch check, no "Restarting Bluetooth" and no bt.log flush; and bt_park_reboot_poll() itself could not reboot a
    # headset park (it went through bt_xrec_poll(), which acts only on the phone session's own park). The simulator's
    # bt_hp_poll() is a stub: this checks main.c's side (the one owner); bt_hp_bluedroid.c's side is read in review.
    open_headphones = (
        _press_seq("RIGHT", 3000) + _press_seq("RIGHT", 3200)  # Files -> Setup -> Sync
        + _press_seq("ENTER", 3400) + _press_seq("RIGHT", 3700) + _press_seq("ENTER", 3900)
        + _press_seq("RIGHT", 4300) + _press_seq("ENTER", 4500) + ["snap:on@4850"]
        + _press_seq("BACK", 5000) + ["bt:hp_link:1@5500"]
    )
    detail = []
    oks = []
    # lowbatt: the battery falls below 3450 mV at 13 s: the recording stops, the switch stays on, the battery recovers
    #   to 3500 mV (inside the hysteresis band). No reboot until the switch goes off (40 s), then after the 5 s settle.
    # next_note: REC off at 14 s and on again at 15 s for the next note (off at 25 s): the note is recorded whole; one
    #   reboot after it, with the message shown and bt.log flushed first.
    runs = {
        "lowbatt": ["rec:1@8000", "bt:hp_park:1@10000", "snap:parked@12000", "vbat:3400@13000", "vbat:3500@14000",
                    "snap:held@39000", "rec:0@40000"],
        "next_note": ["rec:1@8000", "bt:hp_park:1@10000", "snap:parked@12000", "rec:0@14000", "rec:1@15000",
                      "rec:0@25000"],
    }
    for tag, evs in runs.items():
        img = w / f"t4_28_{tag}.img"
        out = w / f"t4_28_{tag}_out.img"
        b = ec.ExfatImageBuilder(img, size_mb=8)
        b.write_bytes("/record", "REC_0001.wav", ec.build_pcm_wav(1.0))
        sim = ec.run_fw_sim(img, events=open_headphones + evs, end_ms=70000, out_img=out, bt=True)
        hard = sim["bt_hard_paths"]
        snaps = {s["tag"]: s for s in sim["snaps"]}
        first = _read_sd_file(w, out, "/record/REC_0002.wav", f"t4_28_{tag}_a")
        second = _read_sd_file(w, out, "/record/REC_0003.wav", f"t4_28_{tag}_b")
        btlog = _read_sd_file(w, out, "/cassini/bt.log", f"t4_28_{tag}_log")
        fs_rc, _, _ = ec.fsck_exfat(out)
        common = (
            snaps["on"]["hp_on"] == 1 and snaps["parked"]["hp_on"] == 0 and len(hard) == 1 and sim["rebooted"] == 1
            and sim["reboot_toast"] == "Restarting Bluetooth"
            and b"BT parked (fault while recording), reason 9 (sim headset)" in btlog
            and b"BT parked: recorder idle, restart to recover Bluetooth" in btlog and fs_rc == 0
        )
        if tag == "lowbatt":
            ok = (common and snaps["held"]["t"] == 39000 and 45000 <= hard[0] <= 48000
                  and _wav_intact(first, 4.0, 5.6) and second == b"")
        else:
            ok = (common and 31000 <= hard[0] <= 33000
                  and _wav_intact(first, 5.0, 6.2) and _wav_intact(second, 9.0, 10.2))
        oks.append(ok)
        detail.append(f"{tag}: hard={hard} rebooted={sim['rebooted']} toast={sim['reboot_toast']!r}"
                      f" first={len(first)} second={len(second)} btlog={len(btlog)} fsck={fs_rc}")
    return all(oks), "; ".join(detail)


def t4_14(w: Path) -> Tuple[bool, str]:
    """Album art follows the settled cursor, disappears on tracks and returns after playback."""
    img = w / "albums.img"
    card = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(2.0)
    albums = ("2026 - Volume 1", "2026 - Volume 2", "Singles")
    colors = (b"\x00\xf8", b"\xe0\x07")
    for i, album in enumerate(albums):
        card.write_bytes(f"/music/Band/{album}", "01 - Song.wav", wav)
        card.write_bytes(f"/art/Band/{album}", "cover.rgb", colors[i] * 6400 if i < 2 else b"short")
    events = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:shuffle@2700"]
        + _press_seq("RIGHT", 2750) + ["snap:first@2830"]
        + _press_seq("RIGHT", 2860) + ["snap:moving@2960", "snap:second@3300"]
        + _press_seq("RIGHT", 3350) + ["snap:missing@3750"]
        + _press_seq("LEFT", 3800) + _press_seq("LEFT", 3920) + ["snap:album@4300"]
        + _press_seq("ENTER", 4350) + ["snap:tracks@4650"]
        + _press_seq("ENTER", 4700) + ["snap:playing@5050"]
        + _press_seq("BACK", 5100) + _press_seq("BACK", 5400) + ["snap:return@5900"]
    )
    sim = ec.run_fw_sim(img, events=events, end_ms=6050)
    snaps = {s["tag"]: s for s in sim["snaps"]}
    crcs = {tag: s["cover_crc32"] for tag, s in snaps.items() if s["cover_crc32"]}
    first, second = [zlib.crc32(pixel * 1600) for pixel in colors]
    ok = (
        crcs == {"second": second, "album": first, "return": first}
        and snaps["first"]["reads"] == snaps["moving"]["reads"] == snaps["shuffle"]["reads"]
        and snaps["second"]["bar_l"] == "Band" and snaps["second"]["bar_sub"] == "2/3"
        and snaps["second"]["rows"][0]["n"] == "Volume 2"
        and snaps["missing"]["rows"][0]["n"] == "Singles"
        and snaps["album"]["footer"] == "2026 · 1 track · OK Open"
        and snaps["tracks"]["bar_l"] == "Volume 1"
        and snaps["tracks"]["rows"][0]["n"] == snaps["playing"]["player_date"] == "Song"
    )
    return ok, str([(k, v["scr"], v["reads"], v["cover_crc32"], v["bar_l"], v["rows"][0]["n"],
                     v["player_date"], v["footer"]) for k, v in snaps.items()])


def t4_15(w: Path) -> Tuple[bool, str]:
    """Book artwork mirrors author and flat folders independently of Music."""
    img = w / "books.img"
    card = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(2.0)
    for book in ("Austen/Emma", "Austen/Persuasion", "Dracula"):
        card.write_bytes(f"/audiobooks/{book}", "01.wav", wav)
    red, green = b"\x00\xf8", b"\xe0\x07"
    card.write_bytes("/book-art/Austen/Persuasion", "cover.rgb", b"short")
    card.write_bytes("/book-art/Austen/Emma", "cover.rgb", red * 6400)
    card.write_bytes("/book-art/Dracula", "cover.rgb", green * 6400)
    card.write_bytes("/art/Austen/Persuasion", "cover.rgb", red * 6400)
    events = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:author@2950"]
        + _press_seq("ENTER", 3000) + ["snap:first@3450"]
        + _press_seq("RIGHT", 3500) + ["snap:missing@3950"]
        + _press_seq("BACK", 4000) + ["snap:authors@4450"]
        + _press_seq("RIGHT", 4500) + ["snap:other@4900"]
        + _press_seq("ENTER", 4950) + ["snap:flat@5400"]
        + _press_seq("ENTER", 5450) + ["snap:chapters@5750"]
        + _press_seq("BACK", 5800) + ["snap:return@6250"]
        + _press_seq("BACK", 6300) + ["snap:root@6650"]
    )
    sim = ec.run_fw_sim(img, events=events, end_ms=6800)
    sn = {s["tag"]: s for s in sim["snaps"]}
    crcs = {k: v["cover_crc32"] for k, v in sn.items() if v["cover_crc32"]}
    expected = {k: zlib.crc32(red * 1600) for k in ("author", "authors", "first")}
    expected.update({k: zlib.crc32(green * 1600) for k in ("flat", "return")})
    ok = (
        crcs == expected
        and sn["author"]["rows"][0]["n"] == "Austen" and "2 books" in sn["author"]["footer"]
        and sn["first"]["bar_l"] == "Austen" and sn["first"]["bar_sub"] == "1/2"
        and "1 chapter" in sn["first"]["footer"]
        and sn["missing"]["rows"][0]["n"] == "Persuasion"
        and sn["flat"]["rows"][0]["n"] == sn["chapters"]["bar_l"] == "Dracula"
        and sn["other"]["rows"][0]["n"] == sn["root"]["rows"][0]["n"] == "Other"
        and sn["root"]["sel"] == 1
    )
    return ok, str([(k, v["cover_crc32"], v["bar_l"], v["bar_sub"], v["rows"][0]["n"],
                     v["footer"]) for k, v in sn.items()])


def t4_16(w: Path) -> Tuple[bool, str]:
    """Two independent hundred-book lists, natural order, cursor and scroll on both BACKs."""
    img = w / "series.img"
    card = ec.ExfatImageBuilder(img, size_mb=8)
    wav = ec.build_pcm_wav(0.1)
    for author in ("A", "B", "C", "D"):
        card.write_bytes(f"/audiobooks/{author}/Solo", "01.wav", wav)
    for series in ("Series EN", "Series IT"):
        for i in range(100, 0, -1):
            card.write_bytes(f"/audiobooks/{series}/Book {i}", "01.wav", wav)
    events = _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500)
    for i in range(5):
        events += _press_seq("RIGHT", 2700 + 150*i)
    events += ["snap:author@3500"] + _press_seq("ENTER", 3600) + ["snap:books@3900"]
    for i in range(20):
        events += _press_seq("VOL_DOWN", 4000 + 150*i)
    events += (
        ["snap:last@7100"] + _press_seq("ENTER", 7200) + ["snap:chapters@7500"]
        + _press_seq("BACK", 7600) + ["snap:back_book@7900"]
        + _press_seq("BACK", 8000) + ["snap:back_author@8300"]
        + _press_seq("ENTER", 8400) + ["snap:again@8700"]
        + _press_seq("BACK", 8800) + _press_seq("LEFT", 9100)
        + _press_seq("ENTER", 9400) + ["snap:second@9700"]
    )
    sim = ec.run_fw_sim(img, events=events, end_ms=9900, bt=True)
    sn = {s["tag"]: s for s in sim["snaps"]}
    positions = {k: (v["fc"], v["sel"], v["scroll"]) for k, v in sn.items()}
    ok = (
        sim["books_count"] == 204
        and positions["author"] == positions["back_author"] == (6, 5, 3)
        and "100 books" in sn["author"]["footer"]
        and positions["books"] == positions["second"] == (100, 0, 0)
        and sn["books"]["bar_l"] == "Series IT" and sn["second"]["bar_l"] == "Series EN"
        and positions["last"] == positions["back_book"] == positions["again"] == (100, 99, 97)
        and sn["chapters"]["bar_l"] == "Book 100" and positions["chapters"] == (1, 0, 0)
    )
    return ok, str([(k, positions[k], v["bar_l"], v["footer"]) for k, v in sn.items()])


def t4_17(w: Path) -> Tuple[bool, str]:
    """Cold resume selects the matching series, book and chapter before opening CWX."""
    img = w / "resume.img"
    card = ec.ExfatImageBuilder(img, size_mb=8)
    short = ec.build_pcm_wav(1.0)
    book = "/audiobooks/Geronimo IT/Volume 2"
    for folder in ("Geronimo EN/Volume 2", "Geronimo IT/Volume 1", "Geronimo IT/Volume 2"):
        card.write_bytes("/audiobooks/" + folder, "01.wav", short)
    wav = ec.build_pcm_wav(30.0)
    card.write_bytes(book, "02.wav", wav)
    card.write_bytes(book, "02.cwx", ec.build_cwx1([(5000, 9000, 0, 1, "Secondo")], duration_ms=30000))
    card.write_bytes("/book-art/Geronimo EN/Volume 2", "cover.rgb", b"\xe0\x07" * 6400)
    card.write_bytes("/book-art/Geronimo IT/Volume 2", "cover.rgb", b"\x00\xf8" * 6400)
    empty = ("", "", 0, 0, 0, 0, 0)
    card.write_bytes("/cassini", "last_loc.bin", ec.build_ofl2(1, [empty, (book, "02.wav", 5, 2, 2, 1, 0), empty]))
    ap = str(ec.PROBES.get_apmem_probe())
    ec.run_json_cmd([ap, "save_load_pos", str(img), book, "02.wav", str(len(wav)), "5"])
    ec.run_json_cmd([ap, "save_summary", str(img), book, "2", "1", "2"])
    events = (
        _press_seq("RIGHT", 2300) + _press_seq("ENTER", 2500) + ["snap:series@3000"]
        + _press_seq("ENTER", 3100) + ["snap:book@3600"]
        + _press_seq("ENTER", 3700) + ["snap:chapter@4000"]
        + _press_seq("ENTER", 4100) + ["snap:player@4500"]
        + _press_seq("BACK", 4600) + ["snap:back@4900"]
        + _press_seq("BACK", 5000) + ["snap:cover@5500"]
    )
    sim = ec.run_fw_sim(img, events=events, end_ms=5700)
    sn = {s["tag"]: s for s in sim["snaps"]}
    last = ec.run_fw_sim(img, events=_press_seq("LEFT", 2300) + _press_seq("ENTER", 2500)
                         + ["snap:last@2900"], end_ms=3000)["snaps"][0]
    ok = (
        all(sn[k]["sel"] == 1 for k in ("series", "book", "chapter", "back", "cover"))
        and all(sn[k]["cover_crc32"] == zlib.crc32(b"\x00\xf8" * 1600) for k in ("series", "book", "cover"))
        and "ch 2 of 2" in sn["book"]["footer"]
        and all(v["scr"] == 4 and v["is_tr_screen"] and v["pos"] == 5 for v in (last, sn["player"]))
    )
    return ok, str([(v["tag"], v["sel"], v["cover_crc32"], v["footer"], v["scr"],
                     v["is_tr_screen"], v["pos"]) for v in [*sn.values(), last]])


def t4_29(w: Path) -> Tuple[bool, str]:
    """A phone that reported pending work loses the link partway through a download."""
    img = w / "t4_29.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/record", "REC_0042.wav", ec.build_pcm_wav(1.0))
    phone = (_press_seq("RIGHT", 3000) + _press_seq("RIGHT", 3200)
             + _press_seq("ENTER", 3400) + _press_seq("ENTER", 3700))
    # SYNC,1 stays latched across a disconnect. The transfer display expires before the link times out.
    transfer = ["bt:queue:1@5000", "bt:xfer_dn:68@6000", "snap:rx@6800", "bt:xfer_stale@8100"]
    drop = transfer + ["bt:drop@11000"]
    results = {}
    screens = {}
    after_back = {}

    def run(name, events):
        sim = ec.run_fw_sim(img, events=events, end_ms=57000, bt=True)
        rx = sim["snaps"][0]
        screens[name] = (rx["scr"], rx["bt_pct"])
        if len(sim["snaps"]) > 1:
            after_back[name] = sim["snaps"][1]["scr"]
        results[name] = [t for t in sim["bt_pokes"] if t >= 11000]
        return results[name]

    home = run("home", drop)
    screen = run("phone", phone + drop)
    # A reconnect stops the remaining pages. Another drop may retry once more, then the cap applies.
    retry = run("retry", phone + drop + ["bt:queue:1@15500", "bt:xfer_dn:77@16000", "bt:drop@17000",
                                         "bt:queue:1@21500", "bt:xfer_dn:81@22000", "bt:drop@23000"])
    complete = transfer + ["bt:queue:0@10000", "bt:drop@11000"]
    done = run("done", phone + complete)
    # A pass with both an initial and a final report has already handed the file to the phone.
    finished = transfer + ["bt:xfer_dn:100@8800", "bt:queue:1@10000", "bt:drop@11000"]
    processing = run("processing", phone + finished)
    home_processing = run("home_processing", finished)
    # No final report after reconnecting, even before the first byte. The phone needs another wake.
    early = run("home_early", finished + ["bt:queue:1@12500", "bt:drop@13500"])
    manual = run("disabled", ["bt:auto_sync:0@1"] + phone + drop)
    # BACK after the first page must preserve the two remaining deadlines. It must not
    # start another round after a successful pass, even when the file has no sidecar yet.
    back = _press_seq("BACK", 16000) + ["snap:home@17500"]
    handed = run("handed", phone + drop + back)
    processing_back = run("processing_back", phone + finished + back)
    done_back = run("done_back", phone + complete + back)
    ok = (
        all(rx == (0 if name.startswith("home") else 9, 68) for name, rx in screens.items())
        and after_back == {"handed": 0, "processing_back": 0, "done_back": 0}
        and all(len(p) == 3 and 14000 <= p[0] <= 14600 and 29000 <= p[1] <= 29800 and 52000 <= p[2] <= 53000
                for p in (home, screen, handed))
        and len(retry) == 2 and 14000 <= retry[0] <= 14600 and 20000 <= retry[1] <= 20600
        and len(early) == 3 and 16500 <= early[0] <= 17000
        and not done and not processing and not home_processing and not manual
        and not processing_back and not done_back
    )
    return ok, f"screen and progress={screens}, after BACK={after_back}, pages after link loss (ms)={results}"


def t4_30(w: Path) -> Tuple[bool, str]:
    """Keep the phone reachable when REC starts across a closing sync or a live transfer drops."""
    img = w / "t4_30.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    b.write_bytes("/cassini", "settings.bin", _settings_screen_never())
    b.write_bytes("/record", "REC_0042.wav", ec.build_pcm_wav(1.0))
    rec = ["rec:1@5500", "snap:rec@7500", "rec:0@75000", "snap:stop@78000"]
    # The last SYNC,0 belongs to the preceding round. The phone leaves without learning about REC.
    held = ec.run_fw_sim(img, events=["bt:queue:0@4200", "bt:drop@6100"] + rec, end_ms=80000, bt=True)
    # The phone saw the live file, then timed out between windows. Its next connection cancels the later pages.
    live = ec.run_fw_sim(img, events=rec + [
        "bt:queue:1@8100", "bt:xfer_dn:68@8800", "bt:xfer_stale@10900", "bt:drop@14000",
        "bt:auth@19500", "bt:queue:1@20100", "bt:drop@21000",
    ], end_ms=80000, bt=True)
    # A live download can span Stop. Its two queue reports still belong to the same pass.
    spanning = ec.run_fw_sim(img, events=rec + [
        "bt:queue:1@8100", "bt:xfer_dn:68@60000", "bt:xfer_dn:100@79500",
        "bt:queue:1@80000", "bt:drop@81000",
    ], end_ms=130000, bt=True)
    pages = [[t for t in s["bt_pokes"] if 6000 < t < 75000] for s in (held, live)]
    ok = (
        len(pages[0]) == 3 and 9100 <= pages[0][0] <= 9400
        and len(pages[1]) == 1 and 17000 <= pages[1][0] <= 17300
        and not [t for t in spanning["bt_pokes"] if t >= 75000]
        and len(spanning["bt_starts"]) == 1 and not spanning["bt_stops"]
        and all(len(s["bt_starts"]) == 1 and not s["bt_stops"] and s["snaps"][0]["scr"] == 1
                and s["snaps"][1]["scr"] == 2 and 75000 <= s["bt_pokes"][-1] <= 75400
                for s in (held, live))
    )
    return ok, f"held={held['bt_pokes']} live={live['bt_pokes']} spanning={spanning['bt_pokes']}"


def t4_31(w: Path) -> Tuple[bool, str]:
    """Reopening Phone after a missed automatic sync wakes the phone for the queued file."""
    img = w / "t4_31.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/cassini", "settings.bin", _settings_screen_never())
    # A fresh Phone session without queued work just waits for the app. With a saved recording
    # the initial 75 s window has elapsed, and the 2 min retry is still in the future.
    phone = (_press_seq("RIGHT", 95000) + _press_seq("RIGHT", 95200) + _press_seq("ENTER", 95400)
             + _press_seq("ENTER", 95700) + ["snap:phone@98500"])
    quiet = ec.run_fw_sim(img, events=phone, end_ms=120000, bt=True)
    b.write_bytes("/record", "REC_0042.wav", ec.build_pcm_wav(1.0))
    queued = ec.run_fw_sim(img, events=phone + ["bt:auth@100000"], end_ms=120000, bt=True)
    disabled = ec.run_fw_sim(img, events=["bt:auto_sync:0@1"] + phone, end_ms=120000, bt=True)
    pages = [t for t in queued["bt_pokes"] if t >= 95000]
    ok = (
        all(s["snaps"][0]["scr"] == 9 and s["snaps"][0]["phone_on"] for s in (quiet, queued, disabled))
        and len(queued["bt_starts"]) == 2 and len(queued["bt_stops"]) == 1
        and len(pages) == 1 and 95700 <= pages[0] <= 97000
        and not quiet["bt_pokes"] and not disabled["bt_pokes"]
    )
    return ok, f"queued={queued['bt_pokes']} quiet={quiet['bt_pokes']} disabled={disabled['bt_pokes']}"


def t4_32(w: Path) -> Tuple[bool, str]:
    """A paired recorder with Auto sync off explains the wait. Enabling it sends the queued file."""
    img = w / "t4_32.img"
    b = ec.ExfatImageBuilder(img, size_mb=16)
    b.write_bytes("/cassini", "settings.bin", _settings_screen_never())
    record = (["rec:1@3100", "snap:live@5200", "rec:0@8000", "snap:saved@8500"]
              + _press_seq("BACK", 11600) + ["snap:home@13000"])
    # From Home open Settings, scroll to Auto sync, then toggle it with +.
    toggle = _press_seq("RIGHT", 14000) + _press_seq("ENTER", 14300)
    for row in range(10):
        toggle += _press_seq("RIGHT", 14700 + row * 200)
    toggle += _press_seq("VOL_UP", 17000) + _press_seq("BACK", 17500) + ["snap:queued@18000"]
    off = ec.run_fw_sim(img, events=["bt:auto_sync:0@1"] + record + toggle, end_ms=21500, bt=True)
    on = ec.run_fw_sim(img, events=["bt:auto_sync:1@1"] + record, end_ms=21500, bt=True)
    snaps = {s["tag"]: s for s in off["snaps"]}
    ok = (
        all(snaps[k]["phone_on"] == 0 for k in ("live", "saved", "home"))
        and snaps["home"]["bt_unsynced_count"] == 1
        and "1 unsynced · Auto sync Off" in snaps["home"]["home_d1"]
        and snaps["queued"]["phone_on"] == 1
        and len(off["bt_pokes"]) == 1 and 17000 <= off["bt_pokes"][0] < 18000
        and len(on["bt_pokes"]) == 2 and 3100 <= on["bt_pokes"][0] < 3500
        and 8000 <= on["bt_pokes"][1] < 8500
    )
    return ok, f"off then enabled={off['bt_pokes']} enabled from boot={on['bt_pokes']} home={snaps['home']['home_d1']}"


def t4_33(w: Path) -> Tuple[bool, str]:
    """Debug samples PD0 on both builds, including BACK until release."""
    img = w / "debug.img"
    b = ec.ExfatImageBuilder(img, size_mb=8)
    b.write_bytes("/cassini", "settings.bin", _settings_screen_never())
    for bt in (False, True):
        events = _press_seq("RIGHT", 2400) + _press_seq("ENTER", 2700)
        for row in range(14 if bt else 11):
            events += _press_seq("RIGHT", 3000 + row * 180)
        events += _press_seq("ENTER", 5700) + ["snap:idle@6000"]
        events += _press_seq("VOL_DOWN", 6200, 400) + ["snap:volume@6450"]
        events += _press_seq("BACK", 6800, 400) + ["snap:back@7050", "snap:done@7450"]
        result = ec.run_fw_sim(img, events=events, end_ms=7600, bt=bt)
        samples = [s["debug_adc"] for s in result["snaps"]]
        if samples != [4095, 2000, 2368, 0] or result["snaps"][-1]["scr"] != 6:
            return False, f"BT={bt} adc={samples} screens={[s['scr'] for s in result['snaps']]}"
    return True, "Live ADC and BACK release verified"


TIER4_CASES: List[Tuple[str, str, Callable[[Path], Tuple[bool, str]]]] = [
    ("T4-01", "Workflow", t4_01), ("T4-02", "Workflow", t4_02), ("T4-03", "Workflow", t4_03),
    ("T4-04", "Workflow", t4_04), ("T4-05", "Workflow", t4_05), ("T4-06", "Workflow", t4_06),
    ("T4-07", "Workflow", t4_07), ("T4-08", "Workflow", t4_08), ("T4-09", "Workflow", t4_09),
    ("T4-10", "Workflow", t4_10), ("T4-11", "Workflow", t4_11), ("T4-12", "Workflow", t4_12),
    ("T4-13", "Workflow", t4_13), ("T4-14", "Workflow", t4_14), ("T4-15", "Workflow", t4_15),
    ("T4-16", "Workflow", t4_16), ("T4-17", "Workflow", t4_17),
    ("T4-21", "PhoneLink", t4_21), ("T4-22", "PhoneLink", t4_22), ("T4-23", "PhoneLink", t4_23),
    ("T4-24", "PhoneLink", t4_24), ("T4-25", "PhoneLink", t4_25),
    ("T4-26", "PhoneLink", t4_26), ("T4-27", "PhoneLink", t4_27), ("T4-28", "PhoneLink", t4_28),
    ("T4-29", "PhoneLink", t4_29), ("T4-30", "PhoneLink", t4_30), ("T4-31", "PhoneLink", t4_31),
    ("T4-32", "PhoneLink", t4_32), ("T4-33", "Workflow", t4_33),
]
