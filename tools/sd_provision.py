#!/usr/bin/env python3
"""
Shared microSD provisioning helper for Cassini OpenFW (SL6801).

Creates the standard OpenFW directory layout (`/record`, `/record-ns`,
`/audiobooks`, `/music`, `/cassini`) and copies the self-contained
`sdcard/**/README.html` documentation files onto either:
  - a mounted filesystem directory (`provision_sd_dir`), or
  - an unmounted raw exFAT image (`provision_exfat_image`), using a temporary
    host C helper compiled against `open_fw/src/exfat.c` (no root loop-mount).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from typing import Dict, List, Optional, Sequence, Tuple

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

REPO_ROOT = TOOLS_DIR.parent
DEFAULT_SDCARD_DIR = REPO_ROOT / "sdcard"

SD_DIRS: Tuple[str, ...] = ("record", "record-ns", "audiobooks", "music", "cassini")
SD_README_REL_PATHS: Tuple[str, ...] = (
    "README.html",
    "record/README.html",
    "record-ns/README.html",
    "audiobooks/README.html",
    "music/README.html",
    "cassini/README.html",
)


def validate_sdcard_skeleton(sdcard_dir: Path = DEFAULT_SDCARD_DIR) -> None:
    """Verify all 6 README.html skeleton files exist and no .wav/.mp3 files are tracked in sdcard/."""
    if not sdcard_dir.is_dir():
        raise FileNotFoundError(f"sdcard skeleton directory not found: {sdcard_dir}")
    wavs = [p for p in sdcard_dir.rglob("*") if p.is_file() and p.suffix.lower() in (".wav", ".mp3")]
    if wavs:
        raise ValueError(f"sdcard skeleton must not contain .wav/.mp3 files: {wavs}")
    for rel in SD_README_REL_PATHS:
        p = sdcard_dir / rel
        if not p.is_file():
            raise FileNotFoundError(f"Missing required sdcard skeleton file: {p}")


def _dos_timestamp_now() -> int:
    now = datetime.now(timezone.utc)
    yr = max(1980, min(2107, now.year))
    dos_date = ((yr - 1980) << 9) | (now.month << 5) | now.day
    dos_time = (now.hour << 11) | (now.minute << 5) | (now.second // 2)
    return (dos_date << 16) | dos_time


def _atomic_copy_file(src: Path, dst: Path) -> None:
    tmp = dst.parent / f".{dst.name}.tmp.{os.getpid()}"
    try:
        shutil.copyfile(src, tmp)
        with open(tmp, "rb") as f:
            os.fsync(f.fileno())
        tmp.replace(dst)
    except Exception:
        tmp.unlink(missing_ok=True)
        raise


def provision_sd_dir(
    target_root: Path,
    sdcard_dir: Path = DEFAULT_SDCARD_DIR,
    overwrite: bool = False,
    create_root: bool = True,
) -> Dict[str, List[Path]]:
    """Create the 5 OpenFW SD directories and copy README.html files into target_root."""
    validate_sdcard_skeleton(sdcard_dir)
    target_root = Path(target_root)
    if target_root.exists() and not target_root.is_dir():
        raise NotADirectoryError(f"Target root is not a directory: {target_root}")

    dirs_created: List[Path] = []
    if not target_root.exists():
        if not create_root:
            raise FileNotFoundError(f"Mountpoint directory does not exist: {target_root}")
        target_root.mkdir(parents=True, exist_ok=True)
        dirs_created.append(target_root)

    for d in SD_DIRS:
        dp = target_root / d
        if dp.exists() and not dp.is_dir():
            raise NotADirectoryError(f"Expected directory at {dp}, found file")
        if not dp.exists():
            dp.mkdir(parents=True, exist_ok=True)
            dirs_created.append(dp)

    copied: List[Path] = []
    skipped: List[Path] = []
    for rel in SD_README_REL_PATHS:
        src = sdcard_dir / rel
        dst = target_root / rel
        if dst.exists() and dst.is_dir():
            raise IsADirectoryError(f"Expected file at {dst}, found directory")
        if dst.exists() and not overwrite:
            skipped.append(dst)
            continue
        _atomic_copy_file(src, dst)
        copied.append(dst)

    return {
        "dirs_created": dirs_created,
        "copied": copied,
        "skipped": skipped,
    }


_EXFAT_PROVISION_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "openfw_fs.h"

static int file_read_sectors(void *ctx, uint32_t lba, uint32_t count, void *buf) {
    FILE *fp = (FILE *)ctx;
    if (fseeko(fp, (off_t)lba * 512LL, SEEK_SET) != 0) return -1;
    size_t want = (size_t)count * 512u;
    if (fread(buf, 1, want, fp) != want) return -1;
    return 0;
}

static int file_write_sectors(void *ctx, uint32_t lba, uint32_t count, const void *buf) {
    FILE *fp = (FILE *)ctx;
    if (fseeko(fp, (off_t)lba * 512LL, SEEK_SET) != 0) return -1;
    size_t want = (size_t)count * 512u;
    if (fwrite(buf, 1, want, fp) != want) return -1;
    return 0;
}

static uint8_t *read_host_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseeko(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    off_t sz = ftello(fp);
    if (sz < 0 || fseeko(fp, 0, SEEK_SET) != 0) { fclose(fp); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (!buf) { fclose(fp); return NULL; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_len = (size_t)sz;
    return buf;
}

int main(int argc, char **argv) {
    if (argc != 10) {
        fprintf(stderr, "usage: exfat_provision <img> <overwrite:0|1> <dos_ts_hex> <root_html> <rec_html> <recns_html> <ab_html> <mus_html> <cas_html>\n");
        return 2;
    }
    const char *img_path = argv[1];
    int overwrite = atoi(argv[2]);
    uint32_t dos_ts = (uint32_t)strtoul(argv[3], NULL, 16);

    FILE *fp = fopen(img_path, "r+b");
    if (!fp) { perror("fopen img"); return 1; }
    if (fseeko(fp, 0, SEEK_END) != 0) { fclose(fp); return 1; }
    off_t img_sz = ftello(fp);
    if (img_sz < 512) { fclose(fp); return 1; }

    blkdev_t dev = { file_read_sectors, file_write_sectors, (uint32_t)(img_sz / 512LL), fp };
    exfat_vol_t vol;
    if (exfat_mount(&vol, &dev) != 0) {
        fprintf(stderr, "exfat_mount failed\n");
        fclose(fp);
        return 1;
    }
    exfat_set_timestamp(&vol, dos_ts ? dos_ts : 0x5D738420u);

    static const char *const dirs[5] = { "record", "record-ns", "audiobooks", "music", "cassini" };
    for (int i = 0; i < 5; i++) {
        if (exfat_mkdir(&vol, dirs[i]) != 0) {
            fprintf(stderr, "exfat_mkdir(%s) failed\n", dirs[i]);
            fclose(fp);
            return 1;
        }
    }

    struct {
        const char *dir_path;
        const char *full_path;
        const char *host_path;
    } files[6] = {
        { "/",           "/README.html",            argv[4] },
        { "/record",     "/record/README.html",     argv[5] },
        { "/record-ns",  "/record-ns/README.html",  argv[6] },
        { "/audiobooks", "/audiobooks/README.html", argv[7] },
        { "/music",      "/music/README.html",      argv[8] },
        { "/cassini",    "/cassini/README.html",    argv[9] },
    };

    for (int i = 0; i < 6; i++) {
        exfat_entry_t existing;
        int found = (exfat_find_path(&vol, files[i].full_path, &existing) == 0);
        if (found) {
            if (existing.is_dir) {
                fprintf(stderr, "%s is a directory\n", files[i].full_path);
                fclose(fp);
                return 1;
            }
            if (!overwrite) {
                continue;
            }
        }

        size_t flen = 0;
        uint8_t *fbuf = read_host_file(files[i].host_path, &flen);
        if (!fbuf) {
            fprintf(stderr, "read_host_file(%s) failed\n", files[i].host_path);
            fclose(fp);
            return 1;
        }

        char tmp_full[128];
        if (strcmp(files[i].dir_path, "/") == 0) {
            snprintf(tmp_full, sizeof(tmp_full), "/.README.tmp");
        } else {
            snprintf(tmp_full, sizeof(tmp_full), "%s/.README.tmp", files[i].dir_path);
        }
        exfat_entry_t tmp_ent;
        if (exfat_find_path(&vol, tmp_full, &tmp_ent) == 0) {
            if (tmp_ent.is_dir) {
                fprintf(stderr, "%s is a directory\n", tmp_full);
                free(fbuf);
                fclose(fp);
                return 1;
            }
            if (exfat_delete_file(&vol, files[i].dir_path, ".README.tmp") != 0) {
                fprintf(stderr, "exfat_delete_file(%s) failed\n", tmp_full);
                free(fbuf);
                fclose(fp);
                return 1;
            }
        }

        exfat_writer_t w;
        if (exfat_create_file(&vol, files[i].dir_path, ".README.tmp", &w) != 0) {
            fprintf(stderr, "exfat_create_file(%s) failed\n", tmp_full);
            free(fbuf);
            fclose(fp);
            return 1;
        }
        if (flen > 0 && exfat_write(&w, fbuf, (uint32_t)flen) != 0) {
            fprintf(stderr, "exfat_write(%s) failed\n", tmp_full);
            (void)exfat_close_file(&w);
            (void)exfat_delete_file(&vol, files[i].dir_path, ".README.tmp");
            free(fbuf);
            fclose(fp);
            return 1;
        }
        free(fbuf);
        if (exfat_close_file(&w) != 0) {
            fprintf(stderr, "exfat_close_file(%s) failed\n", tmp_full);
            (void)exfat_delete_file(&vol, files[i].dir_path, ".README.tmp");
            fclose(fp);
            return 1;
        }
        if (exfat_replace_file(&vol, files[i].dir_path, ".README.tmp", "README.html") != 0) {
            fprintf(stderr, "exfat_replace_file(%s -> %s) failed\n", tmp_full, files[i].full_path);
            (void)exfat_delete_file(&vol, files[i].dir_path, ".README.tmp");
            fclose(fp);
            return 1;
        }
    }

    if (fflush(fp) != 0) {
        perror("fflush img");
        fclose(fp);
        return 1;
    }
    if (fclose(fp) != 0) {
        perror("fclose img");
        return 1;
    }
    return 0;
}
"""


def provision_exfat_image(
    img_path: Path,
    sdcard_dir: Path = DEFAULT_SDCARD_DIR,
    overwrite: bool = False,
) -> None:
    """Create the 5 OpenFW SD dirs and copy README.html files into a raw exFAT image."""
    validate_sdcard_skeleton(sdcard_dir)
    img_path = Path(img_path)
    if not img_path.is_file():
        raise FileNotFoundError(f"exFAT image not found: {img_path}")

    cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise RuntimeError("No host C compiler (cc/gcc/clang) found for exFAT image provisioning")

    exfat_c = REPO_ROOT / "open_fw" / "src" / "exfat.c"
    inc_dir = REPO_ROOT / "open_fw" / "include"
    if not exfat_c.is_file():
        raise FileNotFoundError(f"Missing firmware exfat.c at {exfat_c}")

    with tempfile.TemporaryDirectory(prefix="sd_prov_") as td:
        td_path = Path(td)
        src = td_path / "exfat_provision.c"
        exe = td_path / "exfat_provision"
        src.write_text(_EXFAT_PROVISION_C, encoding="utf-8")
        subprocess.run(
            [
                cc,
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-D_FILE_OFFSET_BITS=64",
                f"-I{inc_dir}",
                str(src),
                str(exfat_c),
                "-o",
                str(exe),
            ],
            check=True,
        )
        args = [
            str(exe),
            str(img_path),
            "1" if overwrite else "0",
            f"{_dos_timestamp_now():08x}",
            *[str(sdcard_dir / rel) for rel in SD_README_REL_PATHS],
        ]
        subprocess.run(args, check=True)


def _find_fsck_exfat() -> Optional[str]:
    return shutil.which("fsck.exfat") or (
        "/usr/sbin/fsck.exfat" if Path("/usr/sbin/fsck.exfat").exists() else None
    )


def _find_mkfs_exfat() -> Optional[str]:
    return shutil.which("mkfs.exfat") or (
        "/usr/sbin/mkfs.exfat" if Path("/usr/sbin/mkfs.exfat").exists() else None
    )


def run_self_test() -> int:
    validate_sdcard_skeleton(DEFAULT_SDCARD_DIR)

    with tempfile.TemporaryDirectory(prefix="sd_provision_test_") as td:
        tmp = Path(td)

        # 0. create_root=False must reject missing mount root without creating it
        missing_mnt = tmp / "missing_mnt"
        missing_err = False
        try:
            provision_sd_dir(missing_mnt, create_root=False)
        except FileNotFoundError:
            missing_err = True
        assert missing_err and not missing_mnt.exists()

        # 1. Test provision_sd_dir() idempotency and existing media + private file preservation
        sd_dir = tmp / "mnt"
        res1 = provision_sd_dir(sd_dir, overwrite=False, create_root=True)
        assert len(res1["copied"]) == 6
        assert len(res1["skipped"]) == 0
        for d in SD_DIRS:
            assert (sd_dir / d).is_dir()
        for rel in SD_README_REL_PATHS:
            assert (sd_dir / rel).read_bytes() == (DEFAULT_SDCARD_DIR / rel).read_bytes()

        # Plant existing files + modified READMEs to check preservation across overwrite=False vs True
        seeded_files = {
            "record/REC_0001.wav": b"RIFF_KEEP_ME_1",
            "record/REC_0002.wav": b"RIFF_KEEP_ME_2",
            "cassini/settings.bin": b"SETTINGS_KEEP_ME\x01\x02",
            "cassini/last_loc.bin": b"OFL2_LAST_LOC_KEEP_ME",
            "cassini.key": bytes(range(32)),
            "bt_bonds.bin": b"BT_BONDS_KEEP_ME\xaa\x55",
        }
        for rel_p, payload in seeded_files.items():
            fp = sd_dir / rel_p
            fp.parent.mkdir(parents=True, exist_ok=True)
            fp.write_bytes(payload)

        custom_root_readme = sd_dir / "README.html"
        custom_root_readme.write_text("custom root readme", encoding="utf-8")
        custom_rec_readme = sd_dir / "record" / "README.html"
        custom_rec_readme.write_text("custom rec readme", encoding="utf-8")

        res2 = provision_sd_dir(sd_dir, overwrite=False, create_root=False)
        assert len(res2["copied"]) == 0 and len(res2["skipped"]) == 6
        assert custom_root_readme.read_text(encoding="utf-8") == "custom root readme"
        assert custom_rec_readme.read_text(encoding="utf-8") == "custom rec readme"
        for rel_p, payload in seeded_files.items():
            assert (sd_dir / rel_p).read_bytes() == payload

        res3 = provision_sd_dir(sd_dir, overwrite=True, create_root=False)
        assert len(res3["copied"]) == 6
        for rel in SD_README_REL_PATHS:
            assert (sd_dir / rel).read_bytes() == (DEFAULT_SDCARD_DIR / rel).read_bytes()
        for rel_p, payload in seeded_files.items():
            assert (sd_dir / rel_p).read_bytes() == payload

        # 2. Test provision_exfat_image() + fsck.exfat -n + private file preservation + full-image rollback
        mkfs = _find_mkfs_exfat()
        if not mkfs:
            raise RuntimeError("mkfs.exfat not found for sd_provision self-test")
        img = tmp / "sd_test.img"
        with img.open("wb") as f:
            f.truncate(4 * 1024 * 1024)
        subprocess.run([mkfs, "-q", "-b", "4096", "-c", "4096", str(img)], check=True)

        cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        assert cc is not None
        img_helper_c = tmp / "img_helper.c"
        img_helper_bin = tmp / "img_helper"
        img_helper_c.write_text(
            r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "openfw_fs.h"

static int rsec(void *ctx, uint32_t lba, uint32_t cnt, void *buf) {
    FILE *fp = (FILE *)ctx;
    if (fseeko(fp, (off_t)lba * 512LL, SEEK_SET) != 0) return -1;
    return fread(buf, 1, (size_t)cnt * 512u, fp) == (size_t)cnt * 512u ? 0 : -1;
}
static int wsec(void *ctx, uint32_t lba, uint32_t cnt, const void *buf) {
    FILE *fp = (FILE *)ctx;
    if (fseeko(fp, (off_t)lba * 512LL, SEEK_SET) != 0) return -1;
    return fwrite(buf, 1, (size_t)cnt * 512u, fp) == (size_t)cnt * 512u ? 0 : -1;
}
static void write_bytes_file(exfat_vol_t *vol, const char *dir, const char *name, const uint8_t *data, uint32_t len) {
    exfat_writer_t w;
    assert(exfat_create_file(vol, dir, name, &w) == 0);
    if (len > 0) assert(exfat_write(&w, data, len) == 0);
    assert(exfat_close_file(&w) == 0);
}
static void verify_file_eq_host(exfat_vol_t *vol, const char *exfat_path, const char *host_path) {
    exfat_entry_t e;
    assert(exfat_find_path(vol, exfat_path, &e) == 0 && !e.is_dir);
    FILE *hf = fopen(host_path, "rb");
    assert(hf != NULL);
    fseeko(hf, 0, SEEK_END);
    off_t hsz = ftello(hf);
    assert(hsz >= 0 && e.size == (uint64_t)hsz);
    fseeko(hf, 0, SEEK_SET);
    uint8_t *ebuf = (uint8_t *)malloc((size_t)e.size + 1u);
    uint8_t *hbuf = (uint8_t *)malloc((size_t)hsz + 1u);
    assert(ebuf && hbuf);
    uint32_t got = 0;
    assert(exfat_read_file(vol, &e, 0u, ebuf, (uint32_t)e.size, &got) == 0 && got == (uint32_t)e.size);
    if (hsz > 0) assert(fread(hbuf, 1, (size_t)hsz, hf) == (size_t)hsz);
    assert(memcmp(ebuf, hbuf, (size_t)e.size) == 0);
    free(ebuf); free(hbuf); fclose(hf);
}

int main(int argc, char **argv) {
    assert(argc >= 3);
    const char *mode = argv[1];
    FILE *fp = fopen(argv[2], strcmp(mode, "verify") == 0 ? "rb" : "r+b");
    assert(fp != NULL);
    fseeko(fp, 0, SEEK_END);
    off_t sz = ftello(fp);
    blkdev_t dev = { rsec, strcmp(mode, "verify") == 0 ? NULL : wsec, (uint32_t)(sz / 512LL), fp };
    exfat_vol_t vol;
    assert(exfat_mount(&vol, &dev) == 0);
    exfat_set_timestamp(&vol, 0x5D738420u);

    if (strcmp(mode, "seed") == 0) {
        assert(argc == 9); /* img + 6 host private files */
        assert(exfat_mkdir(&vol, "record") == 0);
        assert(exfat_mkdir(&vol, "cassini") == 0);
        struct { const char *dir; const char *name; const char *host; } items[6] = {
            { "/record",  "REC_0001.wav", argv[3] },
            { "/record",  "REC_0002.wav", argv[4] },
            { "/cassini", "settings.bin", argv[5] },
            { "/cassini", "last_loc.bin", argv[6] },
            { "/",        "cassini.key",  argv[7] },
            { "/",        "bt_bonds.bin", argv[8] },
        };
        for (int i = 0; i < 6; i++) {
            FILE *hf = fopen(items[i].host, "rb");
            assert(hf != NULL);
            fseeko(hf, 0, SEEK_END);
            off_t l = ftello(hf);
            fseeko(hf, 0, SEEK_SET);
            uint8_t *b = (uint8_t *)malloc((size_t)l + 1u);
            assert(b != NULL);
            if (l > 0) assert(fread(b, 1, (size_t)l, hf) == (size_t)l);
            fclose(hf);
            write_bytes_file(&vol, items[i].dir, items[i].name, b, (uint32_t)l);
            free(b);
        }
        const char *c1 = "custom root readme";
        const char *c2 = "custom rec readme";
        write_bytes_file(&vol, "/", "README.html", (const uint8_t *)c1, (uint32_t)strlen(c1));
        write_bytes_file(&vol, "/record", "README.html", (const uint8_t *)c2, (uint32_t)strlen(c2));
    } else if (strcmp(mode, "fill") == 0) {
        uint32_t free_cls = 0;
        assert(exfat_free_clusters(&vol, &free_cls) == 0);
        if (free_cls > 0u) {
            uint8_t blk[4096];
            memset(blk, 0xA5, sizeof(blk));
            exfat_writer_t w;
            assert(exfat_create_file(&vol, "/", "FILLER.BIN", &w) == 0);
            for (uint32_t c = 0; c < free_cls; c++) {
                if (exfat_write(&w, blk, (uint32_t)vol.cluster_size) != 0) break;
            }
            (void)exfat_close_file(&w);
        }
        uint32_t free_after = 999u;
        assert(exfat_free_clusters(&vol, &free_after) == 0 && free_after == 0u);
    } else if (strcmp(mode, "verify") == 0) {
        assert(argc == 15); /* 6 private files + 6 READMEs */
        const char *dirs[5] = { "/record", "/record-ns", "/audiobooks", "/music", "/cassini" };
        for (int i = 0; i < 5; i++) {
            exfat_entry_t e;
            assert(exfat_find_path(&vol, dirs[i], &e) == 0 && e.is_dir);
        }
        const char *priv_paths[6] = {
            "/record/REC_0001.wav", "/record/REC_0002.wav",
            "/cassini/settings.bin", "/cassini/last_loc.bin",
            "/cassini.key", "/bt_bonds.bin",
        };
        for (int i = 0; i < 6; i++) {
            verify_file_eq_host(&vol, priv_paths[i], argv[3 + i]);
        }
        const char *readme_paths[6] = {
            "/README.html", "/record/README.html", "/record-ns/README.html",
            "/audiobooks/README.html", "/music/README.html", "/cassini/README.html",
        };
        for (int i = 0; i < 6; i++) {
            verify_file_eq_host(&vol, readme_paths[i], argv[9 + i]);
        }
    } else {
        return 2;
    }

    assert(fflush(fp) == 0);
    assert(fclose(fp) == 0);
    return 0;
}
""",
            encoding="utf-8",
        )
        subprocess.run(
            [
                cc,
                "-Wall",
                "-Wextra",
                "-Werror",
                "-D_FILE_OFFSET_BITS=64",
                f"-I{REPO_ROOT / 'open_fw' / 'include'}",
                str(img_helper_c),
                str(REPO_ROOT / "open_fw" / "src" / "exfat.c"),
                "-o",
                str(img_helper_bin),
            ],
            check=True,
        )

        seed_host_dir = tmp / "seed_host"
        seed_host_dir.mkdir()
        priv_host_paths: List[Path] = []
        for rel_p, payload in seeded_files.items():
            hp = seed_host_dir / rel_p.replace("/", "_")
            hp.write_bytes(payload)
            priv_host_paths.append(hp)
        custom_root_host = seed_host_dir / "custom_root.html"
        custom_root_host.write_text("custom root readme", encoding="utf-8")
        custom_rec_host = seed_host_dir / "custom_rec.html"
        custom_rec_host.write_text("custom rec readme", encoding="utf-8")

        subprocess.run(
            [str(img_helper_bin), "seed", str(img), *[str(p) for p in priv_host_paths]],
            check=True,
        )

        # overwrite=False preserves custom root & record READMEs + all private files
        provision_exfat_image(img, overwrite=False)
        provision_exfat_image(img, overwrite=False)
        fsck = _find_fsck_exfat()
        if fsck:
            subprocess.run([fsck, "-n", str(img)], check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        expect_no_ow_readmes = [
            custom_root_host,
            custom_rec_host,
            *[DEFAULT_SDCARD_DIR / rel for rel in SD_README_REL_PATHS[2:]],
        ]
        subprocess.run(
            [
                str(img_helper_bin),
                "verify",
                str(img),
                *[str(p) for p in priv_host_paths],
                *[str(p) for p in expect_no_ow_readmes],
            ],
            check=True,
        )

        # overwrite=True updates all 6 READMEs while preserving all private files
        provision_exfat_image(img, overwrite=True)
        if fsck:
            subprocess.run([fsck, "-n", str(img)], check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        subprocess.run(
            [
                str(img_helper_bin),
                "verify",
                str(img),
                *[str(p) for p in priv_host_paths],
                *[str(DEFAULT_SDCARD_DIR / rel) for rel in SD_README_REL_PATHS],
            ],
            check=True,
        )

        # Full-image overwrite=True failure must preserve existing READMEs & private files cleanly
        subprocess.run([str(img_helper_bin), "fill", str(img)], check=True)
        alt_skel = tmp / "alt_skel"
        for rel in SD_README_REL_PATHS:
            ap = alt_skel / rel
            ap.parent.mkdir(parents=True, exist_ok=True)
            ap.write_text("NEW OVERWRITE SHOULD FAIL\n", encoding="utf-8")
        full_failed = False
        try:
            provision_exfat_image(img, sdcard_dir=alt_skel, overwrite=True)
        except subprocess.CalledProcessError:
            full_failed = True
        assert full_failed, "Expected provision_exfat_image to fail on full image"
        if fsck:
            subprocess.run([fsck, "-n", str(img)], check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        subprocess.run(
            [
                str(img_helper_bin),
                "verify",
                str(img),
                *[str(p) for p in priv_host_paths],
                *[str(DEFAULT_SDCARD_DIR / rel) for rel in SD_README_REL_PATHS],
            ],
            check=True,
        )

    print("sd_provision.py self-test PASSED (provision_sd_dir, provision_exfat_image, full-img rollback, private files, fsck.exfat)")
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Provision Cassini OpenFW SD directory tree & README.html files")
    ap.add_argument("--mount", type=Path, default=None, help="Mounted SD root directory to provision")
    ap.add_argument("--image", type=Path, default=None, help="Raw exFAT image file to provision")
    ap.add_argument("--sdcard-dir", type=Path, default=DEFAULT_SDCARD_DIR, help="Source sdcard/ skeleton directory")
    ap.add_argument("--overwrite", action="store_true", help="Overwrite existing README.html files")
    ap.add_argument("--self-test", action="store_true", help="Run built-in provisioning self-tests")
    args = ap.parse_args(argv)

    if args.self_test:
        return run_self_test()
    if args.mount is None and args.image is None:
        ap.error("Specify --mount <dir>, --image <img_file>, or --self-test")

    if args.mount is not None:
        try:
            res = provision_sd_dir(
                args.mount,
                sdcard_dir=args.sdcard_dir,
                overwrite=args.overwrite,
                create_root=False,
            )
        except (FileNotFoundError, NotADirectoryError) as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            return 1
        print(
            f"Provisioned directory {args.mount}: "
            f"{len(res['dirs_created'])} dir(s) created, "
            f"{len(res['copied'])} README.html copied, "
            f"{len(res['skipped'])} skipped"
        )
    if args.image is not None:
        provision_exfat_image(args.image, sdcard_dir=args.sdcard_dir, overwrite=args.overwrite)
        print(f"Provisioned exFAT image {args.image}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
