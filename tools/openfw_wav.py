"""PCM and Microsoft IMA-ADPCM writers for the WAV layout read by open_fw/src/wav.c.

The chunk encoders carry the step index between block-aligned writes so the
streaming converter need not buffer an entire book. No file or device I/O.

SPDX-License-Identifier: MIT
"""

import struct
from typing import Sequence, Tuple

MAX_WAV_FILE_BYTES = 0x7FFFFFFF  # < 2 GiB (REC_MAX_PCM_BYTES / AGENTS.md)

IMA_MONO_BLOCK_ALIGN = 256
IMA_STEREO_BLOCK_ALIGN = 512
IMA_SAMPLES_PER_BLOCK = 505

IMA_STEP_TABLE: Tuple[int, ...] = (
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
)

IMA_INDEX_TABLE: Tuple[int, ...] = (
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
)


def _encode_ima_nibble(target: int, predictor: int, sidx: int) -> Tuple[int, int, int]:
    step = IMA_STEP_TABLE[sidx]
    diff = target - predictor
    code = 0
    if diff < 0:
        code = 8
        diff = -diff
    if diff >= step:
        code |= 4
        diff -= step
    if diff >= (step >> 1):
        code |= 2
        diff -= (step >> 1)
    if diff >= (step >> 2):
        code |= 1

    diffq = step >> 3
    if code & 4:
        diffq += step
    if code & 2:
        diffq += step >> 1
    if code & 1:
        diffq += step >> 2
    if code & 8:
        predictor -= diffq
    else:
        predictor += diffq
    if predictor > 32767:
        predictor = 32767
    elif predictor < -32768:
        predictor = -32768

    sidx += IMA_INDEX_TABLE[code]
    if sidx < 0:
        sidx = 0
    elif sidx > 88:
        sidx = 88
    return code, predictor, sidx


def encode_ima_adpcm_mono_chunk(
    samples: Sequence[int], step_idx: int = 0, init_step: bool = True
) -> Tuple[bytes, int]:
    """Encode a chunk of mono int16 PCM samples, returning (adpcm_bytes, next_step_idx)."""
    n_samples = len(samples)
    out = bytearray()
    if init_step and n_samples >= 2:
        d0 = abs(int(samples[1]) - int(samples[0]))
        while step_idx < 88 and IMA_STEP_TABLE[step_idx] < d0:
            step_idx += 1
    pos = 0
    while pos < n_samples:
        s0 = max(-32768, min(32767, int(samples[pos])))
        pred = s0
        out.extend(struct.pack("<hBB", s0, step_idx, 0))
        pos += 1
        for _ in range(IMA_MONO_BLOCK_ALIGN - 4):
            s_lo = int(samples[pos]) if pos < n_samples else s0
            pos += 1
            c_lo, pred, step_idx = _encode_ima_nibble(s_lo, pred, step_idx)
            s_hi = int(samples[pos]) if pos < n_samples else s_lo
            pos += 1
            c_hi, pred, step_idx = _encode_ima_nibble(s_hi, pred, step_idx)
            out.append((c_lo & 0x0F) | ((c_hi & 0x0F) << 4))
    return bytes(out), step_idx


def encode_ima_adpcm_mono(samples: Sequence[int]) -> Tuple[bytes, int]:
    """Encode mono int16 PCM samples into 256-byte IMA-ADPCM blocks (spb=505)."""
    n_samples = len(samples)
    if n_samples == 0:
        samples = [0]
        n_samples = 1
    blk, _ = encode_ima_adpcm_mono_chunk(samples, 0, init_step=True)
    return blk, n_samples


def encode_ima_adpcm_stereo_chunk(
    interleaved_samples: Sequence[int],
    idx_l: int = 0,
    idx_r: int = 0,
    init_step: bool = True,
) -> Tuple[bytes, int, int]:
    """Encode a chunk of interleaved stereo int16 PCM, returning (adpcm_bytes, next_idx_l, next_idx_r)."""
    n_frames = len(interleaved_samples) // 2
    out = bytearray()
    if init_step and n_frames >= 2:
        dl = abs(int(interleaved_samples[2]) - int(interleaved_samples[0]))
        dr = abs(int(interleaved_samples[3]) - int(interleaved_samples[1]))
        while idx_l < 88 and IMA_STEP_TABLE[idx_l] < dl:
            idx_l += 1
        while idx_r < 88 and IMA_STEP_TABLE[idx_r] < dr:
            idx_r += 1

    fpos = 0
    while fpos < n_frames:
        l0 = max(-32768, min(32767, int(interleaved_samples[fpos * 2])))
        r0 = max(-32768, min(32767, int(interleaved_samples[fpos * 2 + 1])))
        pred_l = l0
        pred_r = r0
        out.extend(struct.pack("<hBBhBB", l0, idx_l, 0, r0, idx_r, 0))
        fpos += 1

        # 63 groups of (4B L + 4B R) = 504 body bytes = 504 stereo frames
        for _ in range((IMA_STEREO_BLOCK_ALIGN - 8) // 8):
            l_bytes = bytearray(4)
            r_bytes = bytearray(4)
            for b in range(4):
                sl0 = int(interleaved_samples[fpos * 2]) if fpos < n_frames else pred_l
                sr0 = int(interleaved_samples[fpos * 2 + 1]) if fpos < n_frames else pred_r
                fpos += 1
                cl0, pred_l, idx_l = _encode_ima_nibble(sl0, pred_l, idx_l)
                cr0, pred_r, idx_r = _encode_ima_nibble(sr0, pred_r, idx_r)

                sl1 = int(interleaved_samples[fpos * 2]) if fpos < n_frames else pred_l
                sr1 = int(interleaved_samples[fpos * 2 + 1]) if fpos < n_frames else pred_r
                fpos += 1
                cl1, pred_l, idx_l = _encode_ima_nibble(sl1, pred_l, idx_l)
                cr1, pred_r, idx_r = _encode_ima_nibble(sr1, pred_r, idx_r)

                l_bytes[b] = (cl0 & 0x0F) | ((cl1 & 0x0F) << 4)
                r_bytes[b] = (cr0 & 0x0F) | ((cr1 & 0x0F) << 4)
            out.extend(l_bytes)
            out.extend(r_bytes)

    return bytes(out), idx_l, idx_r


def encode_ima_adpcm_stereo(interleaved_samples: Sequence[int]) -> Tuple[bytes, int]:
    """Encode interleaved L/R int16 PCM into 512-byte stereo IMA-ADPCM blocks (spb=505).

    Matches the stereo block decoder in `open_fw/src/wav.c`: 8-byte header (L `<hBB`, R `<hBB`)
    followed by 63 groups of 8 bytes (4 bytes L nibbles + 4 bytes R nibbles).
    """
    n_frames = len(interleaved_samples) // 2
    if n_frames == 0:
        interleaved_samples = [0, 0]
        n_frames = 1
    blk, _, _ = encode_ima_adpcm_stereo_chunk(interleaved_samples, 0, 0, init_step=True)
    return blk, n_frames


def build_ima_adpcm_header_60(
    sample_rate: int,
    channels: int,
    block_align: int,
    samples_per_block: int,
    true_frames: int,
    data_bytes_len: int,
) -> bytes:
    """Build canonical 60-byte Microsoft IMA-ADPCM RIFF header (`data_offset == 60`)."""
    total_size = 60 + data_bytes_len
    if total_size > MAX_WAV_FILE_BYTES:
        raise ValueError(
            f"Output WAV size ({total_size} B) exceeds 2 GiB safety limit ({MAX_WAV_FILE_BYTES} B); split input first"
        )
    byte_rate = (sample_rate * block_align) // samples_per_block
    fmt_chunk = struct.pack(
        "<4sIHHIIHHHH",
        b"fmt ",
        20,
        0x0011,
        channels,
        sample_rate,
        byte_rate,
        block_align,
        4,
        2,
        samples_per_block,
    )
    fact_chunk = struct.pack("<4sII", b"fact", 4, true_frames & 0xFFFFFFFF)
    data_hdr = struct.pack("<4sI", b"data", data_bytes_len)
    riff_size = 4 + len(fmt_chunk) + len(fact_chunk) + len(data_hdr) + data_bytes_len
    riff_hdr = struct.pack("<4sI4s", b"RIFF", riff_size, b"WAVE")
    hdr = riff_hdr + fmt_chunk + fact_chunk + data_hdr
    assert len(hdr) == 60
    return hdr


def build_pcm_header_44(sample_rate: int, channels: int, data_bytes_len: int) -> bytes:
    total_size = 44 + data_bytes_len
    if total_size > MAX_WAV_FILE_BYTES:
        raise ValueError(
            f"Output WAV size ({total_size} B) exceeds 2 GiB safety limit ({MAX_WAV_FILE_BYTES} B)"
        )
    block_align = channels * 2
    byte_rate = sample_rate * block_align
    riff_size = 4 + 24 + 8 + data_bytes_len
    return struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        riff_size,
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
        data_bytes_len,
    )
