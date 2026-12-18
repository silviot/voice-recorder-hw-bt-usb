/* In-memory browser rows: names, ordering, focus and shuffle.
 * SPDX-License-Identifier: MIT
 */
#include "openfw_browse_list.h"

static char openfw_ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

/* Overflow-free natural case-insensitive comparison. */
int openfw_str_natcmp_ci(const char *a, const char *b)
{
    if (!a) a = "";
    if (!b) b = "";
    int first_z_tie = 0;
    while (*a != '\0' || *b != '\0') {
        unsigned char ua = (unsigned char)*a;
        unsigned char ub = (unsigned char)*b;
        if (ua >= '0' && ua <= '9' && ub >= '0' && ub <= '9') {
            size_t za = 0u, zb = 0u;
            while (*a == '0') { za++; a++; }
            while (*b == '0') { zb++; b++; }
            size_t la = 0u, lb = 0u;
            while (a[la] >= '0' && a[la] <= '9') la++;
            while (b[lb] >= '0' && b[lb] <= '9') lb++;
            if (la != lb) {
                return (la < lb) ? -1 : 1;
            }
            for (size_t k = 0u; k < la; k++) {
                if (a[k] != b[k]) {
                    return (a[k] < b[k]) ? -1 : 1;
                }
            }
            if (first_z_tie == 0 && za != zb) {
                first_z_tie = (za > zb) ? -1 : 1;
            }
            a += la;
            b += lb;
            continue;
        }
        unsigned char ca = (unsigned char)openfw_ascii_lower((char)ua);
        unsigned char cb = (unsigned char)openfw_ascii_lower((char)ub);
        if (ca != cb) {
            return (ca < cb) ? -1 : 1;
        }
        if (*a == '\0' && *b == '\0') {
            break;
        }
        a++;
        b++;
    }
    return first_z_tie;
}

static int openfw_utf8_seq_len(const char *s, int rem)
{
    if (!s || rem <= 0 || s[0] == '\0') return 0;
    uint8_t c0 = (uint8_t)s[0];
    if (c0 < 0x80u) return 1;
    if ((c0 & 0xE0u) == 0xC0u) {
        return (rem >= 2 && ((uint8_t)s[1] & 0xC0u) == 0x80u) ? 2 : 0;
    }
    if ((c0 & 0xF0u) == 0xE0u) {
        return (rem >= 3 && ((uint8_t)s[1] & 0xC0u) == 0x80u &&
                ((uint8_t)s[2] & 0xC0u) == 0x80u) ? 3 : 0;
    }
    if ((c0 & 0xF8u) == 0xF0u) {
        return (rem >= 4 && ((uint8_t)s[1] & 0xC0u) == 0x80u &&
                ((uint8_t)s[2] & 0xC0u) == 0x80u && ((uint8_t)s[3] & 0xC0u) == 0x80u) ? 4 : 0;
    }
    return 0;
}

/* UTF-8 codepoint-safe copy: maps '_' -> ' ', collapses spaces, trims ends, never splits UTF-8. */
void openfw_utf8_copy_clean(char *dst, int cap, const char *src, int max_bytes)
{
    if (!dst || cap <= 0) return;
    if (!src || max_bytes == 0) {
        dst[0] = '\0';
        return;
    }
    int slen = (int)openfw_browse_strlen(src);
    if (max_bytes > 0 && max_bytes < slen) {
        slen = max_bytes;
    }
    int out = 0;
    int i   = 0;
    while (i < slen && src[i] != '\0') {
        int clen = openfw_utf8_seq_len(&src[i], slen - i);
        if (clen <= 0) break;
        if (clen == 1) {
            char c = src[i];
            if (c == '_') c = ' ';
            if (c == ' ') {
                if (out == 0 || dst[out - 1] == ' ') {
                    i++;
                    continue;
                }
            }
            if (out + 1 >= cap) break;
            dst[out++] = c;
            i++;
        } else {
            if (out + clen >= cap) break;
            for (int b = 0; b < clen; b++) {
                dst[out++] = src[i + b];
            }
            i += clen;
        }
    }
    while (out > 0 && dst[out - 1] == ' ') {
        out--;
    }
    dst[out] = '\0';
}

static void openfw_utf8_copy_raw(char *dst, int cap, const char *src, int max_bytes)
{
    if (!dst || cap <= 0) return;
    if (!src || src[0] == '\0') {
        dst[0] = '\0';
        return;
    }
    int slen = (int)openfw_browse_strlen(src);
    if (max_bytes >= 0 && max_bytes < slen) {
        slen = max_bytes;
    }
    int out = 0;
    int i   = 0;
    while (i < slen && src[i] != '\0') {
        int clen = openfw_utf8_seq_len(&src[i], slen - i);
        if (clen <= 0 || out + clen >= cap) break;
        for (int b = 0; b < clen; b++) {
            dst[out++] = src[i + b];
        }
        i += clen;
    }
    dst[out] = '\0';
}

void openfw_format_browse_title(char *dst, int cap, const char *path)
{
    if (!dst || cap <= 0) return;
    if (!path || path[0] == '\0') {
        dst[0] = '\0';
        return;
    }
    const char *base = path;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/' && p[1] != '\0') {
            base = p + 1;
        }
    }
    if (openfw_browse_starts_with_ci(path, "/music")) {
        base = openfw_album_title(base);
        /* Keep volume numbers in the short context field when dropping a
         * parenthetical subtitle makes the rest fit (e.g. "Demos, Vol. 2"). */
        int len = (int)openfw_browse_strlen(base);
        if (len >= cap) {
            int left = -1;
            for (int i = 1; i < len; i++) {
                if (base[i] == '(' && base[i - 1] == ' ') left = i - 1;
                if (base[i] == ')' && base[i + 1] == ',' && left > 0 && left + len - i <= cap) {
                    openfw_utf8_copy_clean(dst, cap, base, left);
                    int end = (int)openfw_browse_strlen(dst);
                    openfw_utf8_copy_clean(dst + end, cap - end, base + i + 1, -1);
                    return;
                }
            }
        }
    }
    openfw_utf8_copy_clean(dst, cap, base, -1);
    if (dst[0] == '\0') {
        openfw_utf8_copy_raw(dst, cap, base, -1);
    }
}

int openfw_stem_len(const char *name)
{
    int len = (int)openfw_browse_strlen(name);
    if (len >= 4 && openfw_is_playable_audio_name(name)) {
        len -= 4;
    }
    return len;
}

void openfw_format_entry_title(char *dst, int cap, const ui_file_entry_t *e)
{
    if (!dst || cap <= 0) return;
    if (!e) {
        dst[0] = '\0';
        return;
    }
    int len  = (int)openfw_browse_strlen(e->filename);
    int off  = (int)e->title_off;
    if (off < 0 || off >= len) off = 0;
    int stem = openfw_stem_len(e->filename);
    int rem  = (stem > off) ? (stem - off) : 0;
    if (rem <= 0) {
        off = 0;
        rem = stem;
    }
    openfw_utf8_copy_clean(dst, cap, &e->filename[off], rem);
    if (dst[0] == '\0' && stem > 0) {
        openfw_utf8_copy_raw(dst, cap, e->filename, stem);
    }
}

static int openfw_is_sep_byte(char c)
{
    return (c == ' ' || c == '_' || c == '-' || c == '.' || c == ')' || c == ':') ? 1 : 0;
}

static int openfw_has_letter_in_range(const char *s, int start, int end)
{
    for (int i = start; i < end && s[i] != '\0'; i++) {
        uint8_t c = (uint8_t)s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80u) {
            return 1;
        }
    }
    return 0;
}

static int openfw_match_leading_num(const char *s, int start, int end)
{
    int p = start;
    int digits = 0;
    while (p < end && s[p] >= '0' && s[p] <= '9') {
        digits++;
        p++;
        if (digits > 4) return start;
    }
    if (digits == 0 || p >= end) {
        return start;
    }
    int has_sep = 0;
    while (p < end) {
        if (openfw_is_sep_byte(s[p])) {
            has_sep = 1;
            p++;
        } else if (p + 1 < end && (uint8_t)s[p] == 0xC2u && (uint8_t)s[p + 1] == 0xB7u) {
            has_sep = 1;
            p += 2;
        } else {
            break;
        }
    }
    return (has_sep && p > start) ? p : start;
}

static char openfw_norm_char(char c)
{
    if (c == '_') return ' ';
    return openfw_ascii_lower(c);
}

static int openfw_norm_range_eq(const char *a, int a0, int a1, const char *b, int b0, int b1)
{
    int ia = a0, ib = b0;
    while (ia < a1 && openfw_norm_char(a[ia]) == ' ') ia++;
    while (ib < b1 && openfw_norm_char(b[ib]) == ' ') ib++;
    while (ia < a1 && ib < b1) {
        char ca = openfw_norm_char(a[ia]);
        char cb = openfw_norm_char(b[ib]);
        if (ca != cb) return 0;
        ia++;
        ib++;
        if (ca == ' ') {
            while (ia < a1 && openfw_norm_char(a[ia]) == ' ') ia++;
            while (ib < b1 && openfw_norm_char(b[ib]) == ' ') ib++;
        }
    }
    while (ia < a1 && openfw_norm_char(a[ia]) == ' ') ia++;
    while (ib < b1 && openfw_norm_char(b[ib]) == ' ') ib++;
    return (ia == a1 && ib == b1) ? 1 : 0;
}

static int openfw_parent_prefix_end(const char *raw, int start, int end, const char *parent_name)
{
    if (!parent_name || parent_name[0] == '\0') return start;
    int plen = (int)openfw_browse_strlen(parent_name);
    int ir = start, ip = 0;
    while (ip < plen && openfw_norm_char(parent_name[ip]) == ' ') ip++;
    while (ir < end && openfw_norm_char(raw[ir]) == ' ') ir++;
    while (ip < plen) {
        if (ir >= end) return start;
        char cp = openfw_norm_char(parent_name[ip]);
        char cr = openfw_norm_char(raw[ir]);
        if (cp != cr) return start;
        ip++;
        ir++;
        if (cp == ' ') {
            while (ip < plen && openfw_norm_char(parent_name[ip]) == ' ') ip++;
            while (ir < end && openfw_norm_char(raw[ir]) == ' ') ir++;
        }
    }
    if (ir >= end) return start;
    int sep_start = ir;
    while (ir < end) {
        if (openfw_is_sep_byte(raw[ir])) {
            ir++;
        } else if (ir + 1 < end && (uint8_t)raw[ir] == 0xC2u && (uint8_t)raw[ir + 1] == 0xB7u) {
            ir += 2;
        } else {
            break;
        }
    }
    return (ir > sep_start) ? ir : start;
}

static int openfw_explicit_delim_end(const char *s, int start, int pos, int end)
{
    /* Match explicit delimiter ending right before pos: " - ", ": ", " · " (or "_-_", etc.) */
    if (pos >= start + 3 &&
        openfw_norm_char(s[pos - 3]) == ' ' &&
        s[pos - 2] == '-' &&
        openfw_norm_char(s[pos - 1]) == ' ') {
        return pos;
    }
    if (pos >= start + 2 &&
        s[pos - 2] == ':' &&
        openfw_norm_char(s[pos - 1]) == ' ') {
        return pos;
    }
    if (pos >= start + 4 &&
        openfw_norm_char(s[pos - 4]) == ' ' &&
        (uint8_t)s[pos - 3] == 0xC2u && (uint8_t)s[pos - 2] == 0xB7u &&
        openfw_norm_char(s[pos - 1]) == ' ') {
        return pos;
    }
    (void)end;
    return start;
}

void openfw_compute_title_strips(ui_file_entry_t *entries, int count, const char *parent_name)
{
    if (!entries || count <= 0) return;
    int track_idx[OPENFW_MENU_MAX_FILES];
    int stem_end[OPENFW_MENU_MAX_FILES];
    int offs[OPENFW_MENU_MAX_FILES];
    int nt = 0;

    for (int i = 0; i < count && nt < OPENFW_MENU_MAX_FILES; i++) {
        entries[i].title_off = 0u;
        entries[i].strip_num = 0u;
        entries[i].shared_credit = entries[i].has_versions = 0u;
        if (!entries[i].is_dir && !entries[i].is_header && entries[i].mark != UI_MARK_SHUFFLE) {
            track_idx[nt] = i;
            stem_end[nt]  = openfw_stem_len(entries[i].filename);
            offs[nt]      = 0;
            nt++;
        }
    }
    if (nt <= 0) return;

    /* Pass 1: safe pre-number common prefix (N >= 2) */
    if (nt >= 2) {
        int cp_len = 0;
        int min_rem = stem_end[0] - offs[0];
        for (int t = 1; t < nt; t++) {
            int rem = stem_end[t] - offs[t];
            if (rem < min_rem) min_rem = rem;
        }
        const char *ref = entries[track_idx[0]].filename;
        while (cp_len < min_rem) {
            int clen = openfw_utf8_seq_len(&ref[offs[0] + cp_len], min_rem - cp_len);
            if (clen <= 0 || cp_len + clen > min_rem) break;
            int all_eq = 1;
            for (int t = 1; t < nt; t++) {
                const char *cur = entries[track_idx[t]].filename;
                for (int b = 0; b < clen; b++) {
                    char ca = (clen == 1) ? openfw_norm_char(ref[offs[0] + cp_len]) : ref[offs[0] + cp_len + b];
                    char cb = (clen == 1) ? openfw_norm_char(cur[offs[t] + cp_len]) : cur[offs[t] + cp_len + b];
                    if (ca != cb) { all_eq = 0; break; }
                }
                if (!all_eq) break;
            }
            if (!all_eq) break;
            cp_len += clen;
        }

        int chosen_add = 0;
        /* Check <ParentName> match first, then explicit delimiter, then pre-number separator */
        int p0 = openfw_parent_prefix_end(ref, offs[0], stem_end[0], parent_name);
        if (p0 > offs[0] && p0 - offs[0] <= cp_len) {
            int ok = 1;
            for (int t = 0; t < nt; t++) {
                int cand = offs[t] + (p0 - offs[0]);
                if (cand >= stem_end[t] || !openfw_has_letter_in_range(entries[track_idx[t]].filename, cand, stem_end[t])) {
                    ok = 0; break;
                }
            }
            if (ok) chosen_add = p0 - offs[0];
        }
        if (chosen_add == 0 && cp_len > 0) {
            /* Walk backwards over codepoint-aligned prefixes within [1..cp_len] */
            for (int endp = cp_len; endp >= 2; endp--) {
                if (((uint8_t)ref[offs[0] + endp] & 0xC0u) == 0x80u && endp < cp_len) continue;
                int is_delim = (openfw_explicit_delim_end(ref, offs[0], offs[0] + endp, stem_end[0]) > offs[0]);
                int is_before_num = 0;
                if (!is_delim && openfw_is_sep_byte(ref[offs[0] + endp - 1])) {
                    is_before_num = 1;
                    for (int t = 0; t < nt; t++) {
                        const char *fn = entries[track_idx[t]].filename;
                        int ne = openfw_match_leading_num(fn, offs[t] + endp, stem_end[t]);
                        if (ne == offs[t] + endp || ne >= stem_end[t] ||
                            !openfw_has_letter_in_range(fn, ne, stem_end[t])) {
                            is_before_num = 0;
                            break;
                        }
                    }
                }
                if (is_delim || is_before_num) {
                    int ok = 1;
                    for (int t = 0; t < nt; t++) {
                        int cand = offs[t] + endp;
                        if (cand >= stem_end[t] || !openfw_has_letter_in_range(entries[track_idx[t]].filename, cand, stem_end[t])) {
                            ok = 0; break;
                        }
                    }
                    if (ok) {
                        chosen_add = endp;
                        break;
                    }
                }
            }
        }
        if (chosen_add > 0) {
            for (int t = 0; t < nt; t++) {
                offs[t] += chosen_add;
            }
        }
    }

    /* Pass 2: Leading number strip with per-row non-empty, non-bare-digit, and pairwise-uniqueness guards */
    {
        int num_end[OPENFW_MENU_MAX_FILES];
        uint32_t kill_bits[(OPENFW_MENU_MAX_FILES + 31) / 32];
        for (size_t z = 0u; z < sizeof(kill_bits) / sizeof(kill_bits[0]); z++) {
            kill_bits[z] = 0u;
        }
        for (int t = 0; t < nt; t++) {
            const char *fn = entries[track_idx[t]].filename;
            num_end[t] = openfw_match_leading_num(fn, offs[t], stem_end[t]);
            int row_ok = (num_end[t] > offs[t] &&
                          num_end[t] < stem_end[t] &&
                          openfw_has_letter_in_range(fn, num_end[t], stem_end[t])) ? 1 : 0;
            entries[track_idx[t]].strip_num = (uint8_t)row_ok;
        }
        for (int i = 0; i < nt; i++) {
            for (int j = i + 1; j < nt; j++) {
                if (!entries[track_idx[i]].strip_num && !entries[track_idx[j]].strip_num) {
                    continue;
                }
                int si = entries[track_idx[i]].strip_num ? num_end[i] : offs[i];
                int sj = entries[track_idx[j]].strip_num ? num_end[j] : offs[j];
                if (openfw_norm_range_eq(entries[track_idx[i]].filename, si, stem_end[i],
                                         entries[track_idx[j]].filename, sj, stem_end[j])) {
                    kill_bits[i >> 5] |= (1u << (i & 31));
                    kill_bits[j >> 5] |= (1u << (j & 31));
                }
            }
        }
        for (int t = 0; t < nt; t++) {
            if (entries[track_idx[t]].strip_num &&
                !(kill_bits[t >> 5] & (1u << (t & 31)))) {
                offs[t] = num_end[t];
            } else {
                entries[track_idx[t]].strip_num = 0u;
            }
        }
    }

    /* Pass 3: Post-number common prefix (N >= 2, explicit delimiter or <ParentName> only) */
    if (nt >= 2) {
        int cp_len = 0;
        int min_rem = stem_end[0] - offs[0];
        for (int t = 1; t < nt; t++) {
            int rem = stem_end[t] - offs[t];
            if (rem < min_rem) min_rem = rem;
        }
        const char *ref = entries[track_idx[0]].filename;
        while (cp_len < min_rem) {
            int clen = openfw_utf8_seq_len(&ref[offs[0] + cp_len], min_rem - cp_len);
            if (clen <= 0 || cp_len + clen > min_rem) break;
            int all_eq = 1;
            for (int t = 1; t < nt; t++) {
                const char *cur = entries[track_idx[t]].filename;
                for (int b = 0; b < clen; b++) {
                    char ca = (clen == 1) ? openfw_norm_char(ref[offs[0] + cp_len]) : ref[offs[0] + cp_len + b];
                    char cb = (clen == 1) ? openfw_norm_char(cur[offs[t] + cp_len]) : cur[offs[t] + cp_len + b];
                    if (ca != cb) { all_eq = 0; break; }
                }
                if (!all_eq) break;
            }
            if (!all_eq) break;
            cp_len += clen;
        }

        int chosen_add = 0;
        int p0 = openfw_parent_prefix_end(ref, offs[0], stem_end[0], parent_name);
        if (p0 > offs[0] && p0 - offs[0] <= cp_len) {
            int ok = 1;
            for (int t = 0; t < nt; t++) {
                int cand = offs[t] + (p0 - offs[0]);
                if (cand >= stem_end[t] || !openfw_has_letter_in_range(entries[track_idx[t]].filename, cand, stem_end[t])) {
                    ok = 0; break;
                }
            }
            if (ok) chosen_add = p0 - offs[0];
        }
        if (chosen_add == 0 && cp_len > 0) {
            for (int endp = cp_len; endp >= 2; endp--) {
                if (((uint8_t)ref[offs[0] + endp] & 0xC0u) == 0x80u && endp < cp_len) continue;
                if (openfw_explicit_delim_end(ref, offs[0], offs[0] + endp, stem_end[0]) > offs[0]) {
                    int ok = 1;
                    for (int t = 0; t < nt; t++) {
                        int cand = offs[t] + endp;
                        if (cand >= stem_end[t] || !openfw_has_letter_in_range(entries[track_idx[t]].filename, cand, stem_end[t])) {
                            ok = 0; break;
                        }
                    }
                    if (ok) {
                        chosen_add = endp;
                        break;
                    }
                }
            }
        }
        if (chosen_add > 0) {
            for (int t = 0; t < nt; t++) {
                offs[t] += chosen_add;
            }
        }
    }

    for (int t = 0; t < nt; t++) {
        entries[track_idx[t]].title_off = (uint8_t)offs[t];
    }
}

/* Only some songs on an album may repeat its title. Remove an exact
 * "Album - " prefix after numbering if the resulting stem is still unique.
 * The raw name, order, and any number retained for disambiguation stay put. */
void openfw_music_titles(ui_file_entry_t *entries, int count, const char *album)
{
    if (!entries || count <= 0 || count > OPENFW_MENU_MAX_FILES || !album || !album[0]) return;
    /* Byte positions in the stem, relative to the final display offset.
     * A nonzero word identifies the last word of a parenthetical take. */
    struct part { uint8_t end, split, word; } parts[OPENFW_MENU_MAX_FILES] = {0};
    album = openfw_album_title(album);
    int n = (int)openfw_browse_strlen(album);
    for (int i = 0; i < count; i++) {
        ui_file_entry_t *e = &entries[i];
        if (e->is_dir || e->is_header || e->mark == UI_MARK_SHUFFLE) continue;
        int end = openfw_stem_len(e->filename);
        int off = e->title_off + n;
        if (off + 3 >= end || e->filename[off] != ' ' || e->filename[off + 1] != '-' ||
            e->filename[off + 2] != ' ' ||
            !openfw_norm_range_eq(e->filename, e->title_off, off, album, 0, n)) continue;
        off += 3;
        if (!openfw_has_letter_in_range(e->filename, off, end)) continue;
        int clash = 0;
        for (int j = 0; j < count; j++) {
            const ui_file_entry_t *other = &entries[j];
            if (i != j && openfw_norm_range_eq(e->filename, off, end, other->filename,
                                                other->title_off, openfw_stem_len(other->filename))) {
                clash = 1;
                break;
            }
        }
        if (!clash) e->title_off = (uint8_t)off;
    }

    /* A three-row snapshot may omit the other take of the song. Find the
     * first credit or version delimiter while the full album is available. */
    for (int i = 0; i < count; i++) {
        ui_file_entry_t *e = &entries[i];
        if (e->is_dir || e->is_header || e->mark == UI_MARK_SHUFFLE) continue;
        const char *s = e->filename + e->title_off;
        int end = openfw_stem_len(s);
        parts[i].end = (uint8_t)end;
        for (int k = 1; k + 3 < end; k++) {
            if (s[k] != ' ') continue;
            if (s[k + 1] == '-' && s[k + 2] == ' ') {
                parts[i].split = (uint8_t)(k + 3);
                break;
            }
            if (s[k + 1] == '(' && s[end - 1] == ')') {
                int word = end - 1;
                while (word > k + 2 && s[word - 1] != ' ') word--;
                parts[i].split = (uint8_t)(k + 2);
                parts[i].word = (uint8_t)word;
                break;
            }
        }
    }

    /* Only offer the renderer a shorter name if it is still distinct.
     * Compilations can have two artists singing the same song, or two
     * editions ending in the same word (e.g. Paris live and London live). */
    for (int i = 0; i < count; i++) {
        struct part a = parts[i];
        if (!a.split) continue;
        ui_file_entry_t *e = &entries[i];
        const char *s = e->filename + e->title_off;
        int shared = 0, clash = 0;
        for (int j = 0; j < count && !clash; j++) {
            struct part b = parts[j];
            if (i == j || !b.end) continue;
            const char *t = entries[j].filename + entries[j].title_off;
            int same = a.split == b.split && openfw_norm_range_eq(s, 0, a.split, t, 0, b.split);
            shared |= same;
            if (a.word) {
                clash = same && b.word && openfw_norm_range_eq(s, a.word, a.end - 1, t, b.word, b.end - 1);
            } else {
                clash = openfw_norm_range_eq(s, a.split, a.end, t, 0, b.end) ||
                        (b.split && !b.word && openfw_norm_range_eq(s, a.split, a.end, t, b.split, b.end));
            }
        }
        e->has_versions = a.word && shared && !clash;
        e->shared_credit = !a.word && shared && !clash;
    }
}

/* =========================================================================
 * O(1) Entry Directory Reconstruction & Timestamp Comparison
 * ========================================================================= */
void openfw_entry_dir(const ui_file_entry_t *items, int file_count,
                      const char *browse_dir, const char *browse_root,
                      int idx, char *out, int cap)
{
    if (!out || cap <= 0) return;
    char buf[OPENFW_MENU_DIR_CAP];
    buf[0] = '\0';
    if (items && idx >= 0 && idx < file_count) {
        const ui_file_entry_t *e = &items[idx];
        if (!e->is_header && e->mark != UI_MARK_SHUFFLE) {
            if (!browse_dir || browse_dir[0] == '\0') {
                const char *rec = e->in_record_dir ? "/record" : "/record-ns";
                int p = 0;
                while (rec[p] != '\0' && p + 1 < (int)sizeof(buf)) { buf[p] = rec[p]; p++; }
                buf[p] = '\0';
            } else if (browse_root && browse_root[0] != '\0' && openfw_browse_eq_ci(browse_dir, browse_root)) {
                if (e->loose_root || !e->is_dir) {
                    int p = 0;
                    while (browse_dir[p] != '\0' && p + 1 < (int)sizeof(buf)) { buf[p] = browse_dir[p]; p++; }
                    buf[p] = '\0';
                } else if (e->parent_hdr_idx == 0xFFu) {
                    (void)openfw_browse_join_path(buf, (int)sizeof(buf), browse_root, e->filename);
                } else {
                    uint8_t h = e->parent_hdr_idx;
                    if ((int)h < file_count && items[h].is_header) {
                        char tmp[OPENFW_MENU_DIR_CAP];
                        if (openfw_browse_join_path(tmp, (int)sizeof(tmp), browse_root, items[h].filename)) {
                            (void)openfw_browse_join_path(buf, (int)sizeof(buf), tmp, e->filename);
                        }
                    }
                }
            } else {
                int p = 0;
                while (browse_dir[p] != '\0' && p + 1 < (int)sizeof(buf)) { buf[p] = browse_dir[p]; p++; }
                buf[p] = '\0';
            }
        }
    }
    int p = 0;
    while (buf[p] != '\0' && p + 1 < cap) { out[p] = buf[p]; p++; }
    out[p] = '\0';
}

static int openfw_dt_cmp(const rtc_datetime_t *a, const rtc_datetime_t *b)
{
    if (a->year   != b->year)   return (a->year   < b->year)   ? -1 : 1;
    if (a->month  != b->month)  return (a->month  < b->month)  ? -1 : 1;
    if (a->day    != b->day)    return (a->day    < b->day)    ? -1 : 1;
    if (a->hour   != b->hour)   return (a->hour   < b->hour)   ? -1 : 1;
    if (a->minute != b->minute) return (a->minute < b->minute) ? -1 : 1;
    if (a->second != b->second) return (a->second < b->second) ? -1 : 1;
    return 0;
}

int openfw_files_entry_cmp_desc(const ui_file_entry_t *a, const ui_file_entry_t *b)
{
    int dc = openfw_dt_cmp(&a->dt, &b->dt);
    if (dc != 0) return (dc > 0) ? -1 : 1;
    int nc = openfw_str_natcmp_ci(b->filename, a->filename);
    if (nc != 0) return nc;
    if (a->in_record_dir != b->in_record_dir) {
        return (a->in_record_dir > b->in_record_dir) ? -1 : 1;
    }
    return 0;
}

uint64_t openfw_hash_dir_stem_ci(const char *dir, const char *name)
{
    uint64_t h = 14695981039346656037ULL;
    if (dir) {
        for (const char *p = dir; *p != '\0'; p++) {
            uint8_t c = (uint8_t)openfw_ascii_lower(*p);
            h ^= c;
            h *= 1099511628211ULL;
        }
    }
    h ^= 0xFFu;
    h *= 1099511628211ULL;
    int len = (int)openfw_browse_strlen(name);
    int stem_len = (len >= 4) ? (len - 4) : len;
    for (int i = 0; i < stem_len; i++) {
        uint8_t c = (uint8_t)openfw_ascii_lower(name[i]);
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

int openfw_stem_eq_ci(const char *a, const char *b)
{
    if (!a || !b) {
        return 0;
    }
    int la = (int)openfw_browse_strlen(a);
    int lb = (int)openfw_browse_strlen(b);
    int sa = (la >= 4) ? (la - 4) : la;
    int sb = (lb >= 4) ? (lb - 4) : lb;
    if (sa != sb) {
        return 0;
    }
    for (int i = 0; i < sa; i++) {
        if (openfw_ascii_lower(a[i]) != openfw_ascii_lower(b[i])) {
            return 0;
        }
    }
    return 1;
}

static rtc_datetime_t openfw_dos_to_rtc(uint32_t stamp)
{
    rtc_datetime_t dt = {
        .year    = (uint16_t)(1980u + (stamp >> 25)),
        .month   = (uint8_t)((stamp >> 21) & 15u),
        .day     = (uint8_t)((stamp >> 16) & 31u),
        .hour    = (uint8_t)((stamp >> 11) & 31u),
        .minute  = (uint8_t)((stamp >> 5) & 63u),
        .second  = (uint8_t)((stamp & 31u) * 2u),
        .weekday = 0u,
    };
    if (dt.month < 1u || dt.month > 12u || dt.day < 1u || dt.day > 31u ||
        dt.hour > 23u || dt.minute > 59u || dt.second > 59u) {
        return (rtc_datetime_t){0};
    }
    return dt;
}

rtc_datetime_t openfw_entry_datetime(const exfat_entry_t *entry)
{
    rtc_datetime_t modified = openfw_dos_to_rtc(entry->modified_timestamp);
    return modified.year ? modified : openfw_dos_to_rtc(entry->created_timestamp);
}

/* =========================================================================
 * Universal List Navigation, Header-First Framing & 80 ms WAV Debounce
 * ========================================================================= */
int openfw_list_step_item(const ui_file_entry_t *items, int count, int sel, int dir)
{
    if (!items || count <= 0) return 0;
    if (sel < 0) sel = 0;
    if (sel >= count) sel = count - 1;
    int step = (dir < 0) ? -1 : 1;
    int cand = sel + step;
    while (cand >= 0 && cand < count && items[cand].is_header) {
        cand += step;
    }
    if (cand >= 0 && cand < count && !items[cand].is_header) {
        return cand;
    }
    return sel;
}

int openfw_list_jump_fast(const ui_file_entry_t *items, int count, int sel, int dir, int is_grouped)
{
    if (!items || count <= 0) return 0;
    if (sel < 0) sel = 0;
    if (sel >= count) sel = count - 1;

    if (!is_grouped) {
        int cand = sel + ((dir < 0) ? -5 : 5);
        if (cand < 0) cand = 0;
        if (cand >= count) cand = count - 1;
        if (items[cand].is_header) {
            int alt = openfw_list_step_item(items, count, cand, dir);
            if (!items[alt].is_header) return alt;
        }
        return cand;
    }

    if (dir < 0) {
        /* VOL+ Up: previous Author/Artist group, or Shuffle all at index 0 */
        int cur_hdr = sel;
        while (cur_hdr >= 0 && !items[cur_hdr].is_header) {
            cur_hdr--;
        }
        if (cur_hdr < 0) {
            return (items[0].mark == UI_MARK_SHUFFLE) ? 0 : sel;
        }
        int prev_hdr = cur_hdr - 1;
        while (prev_hdr >= 0 && !items[prev_hdr].is_header) {
            prev_hdr--;
        }
        if (prev_hdr >= 0 && prev_hdr + 1 < count && !items[prev_hdr + 1].is_header) {
            return prev_hdr + 1;
        }
        if (items[0].mark == UI_MARK_SHUFFLE) {
            return 0;
        }
        if (cur_hdr + 1 < count && !items[cur_hdr + 1].is_header) {
            return cur_hdr + 1;
        }
        return sel;
    }

    /* VOL- Down: next Author/Artist group's first item */
    for (int i = sel + 1; i < count; i++) {
        if (items[i].is_header) {
            for (int j = i + 1; j < count; j++) {
                if (!items[j].is_header) return j;
            }
        }
    }
    return sel;
}

int openfw_list_frame_sel(const ui_file_entry_t *items, int count, int sel,
                          int cur_scroll, int visible_rows, int header_first)
{
    if (count <= 0 || visible_rows <= 0) return 0;
    if (sel < 0) sel = 0;
    if (sel >= count) sel = count - 1;
    int max_scroll = (count > visible_rows) ? (count - visible_rows) : 0;
    int scroll = cur_scroll;

    if (items && header_first && sel > 0 && items[sel - 1].is_header) {
        scroll = sel - 1;
    } else {
        if (scroll < 0) scroll = 0;
        if (sel < scroll) {
            scroll = (items && sel > 0 && items[sel - 1].is_header) ? (sel - 1) : sel;
        } else if (sel >= scroll + visible_rows) {
            scroll = sel - (visible_rows - 1);
        }
    }
    int lim = max_scroll;
    if (items && header_first && sel > 0 && items[sel - 1].is_header) {
        int hf_lim = (count > 2) ? (count - 2) : 0;
        if (hf_lim > lim) lim = hf_lim;
    }
    if (scroll > lim) scroll = lim;
    if (scroll < 0) scroll = 0;
    if (sel < scroll) scroll = sel;
    if (sel >= scroll + visible_rows) scroll = sel - (visible_rows - 1);
    return scroll;
}

void openfw_list_sel_counts(const ui_file_entry_t *items, int count, int sel,
                            int *out_ord, int *out_total)
{
    if (out_ord) *out_ord = 0;
    if (out_total) *out_total = 0;
    if (!items || count <= 0) return;
    int total = 0;
    int ord   = 0;
    for (int i = 0; i < count; i++) {
        if (!items[i].is_header) {
            total++;
            if (i == sel) {
                ord = total;
            }
        }
    }
    if (ord == 0 && total > 0) ord = 1;
    if (out_ord) *out_ord = ord;
    if (out_total) *out_total = total;
}

int openfw_wav_probe_due(int pending, uint32_t now_ms, uint32_t deadline_ms)
{
    return (pending && (int32_t)(now_ms - deadline_ms) >= 0) ? 1 : 0;
}

static uint32_t openfw_feistel_round_fn(uint32_t r, uint32_t rnd, uint32_t seed, uint32_t mask)
{
    uint32_t x = r ^ (seed + rnd * 0x9E3779B9u);
    x ^= x >> 16;
    x *= 0x85EBCA6Bu;
    x ^= x >> 13;
    x *= 0xC2B2AE35u;
    x ^= x >> 16;
    return x & mask;
}

static uint16_t openfw_feistel_permute(uint16_t x, uint16_t n, uint32_t seed)
{
    if (n <= 1u) return 0u;
    uint32_t half_bits = 1u;
    while ((1u << (half_bits * 2u)) < (uint32_t)n) {
        half_bits++;
    }
    uint32_t mask = (1u << half_bits) - 1u;
    uint32_t v = (uint32_t)x;
    do {
        uint32_t l = v >> half_bits;
        uint32_t r = v & mask;
        for (uint32_t rnd = 0u; rnd < 4u; rnd++) {
            uint32_t nr = l ^ openfw_feistel_round_fn(r, rnd, seed, mask);
            l = r;
            r = nr;
        }
        v = (l << half_bits) | r;
    } while (v >= (uint32_t)n);
    return (uint16_t)v;
}

uint32_t openfw_shuffle_next_seed(uint32_t seed)
{
    uint32_t s = seed * 1664525u + 1013904223u;
    return s ? s : 1u;
}

void openfw_shuffle_init(music_shuffle_t *sh, uint16_t total_n, uint32_t seed)
{
    if (!sh) return;
    sh->seed      = seed ? seed : 0xA5A55A5Au;
    sh->total_n   = total_n;
    sh->cursor    = 0u;
    sh->cur_album = 0u;
    sh->cur_track = 0u;
}

uint16_t openfw_shuffle_current(const music_shuffle_t *sh)
{
    if (!sh || sh->total_n == 0u) return 0u;
    return openfw_feistel_permute(sh->cursor, sh->total_n, sh->seed);
}

void openfw_shuffle_next(music_shuffle_t *sh)
{
    if (!sh || sh->total_n == 0u) return;
    if ((uint32_t)sh->cursor + 1u < (uint32_t)sh->total_n) {
        sh->cursor++;
    } else {
        sh->cursor = 0u;
        sh->seed   = openfw_shuffle_next_seed(sh->seed);
    }
}

int openfw_shuffle_prev(music_shuffle_t *sh)
{
    if (!sh || sh->total_n == 0u || sh->cursor == 0u) return 0;
    sh->cursor--;
    return 1;
}

int openfw_shuffle_resolve_album(const uint16_t *album_n, uint16_t album_cnt,
                                 uint16_t global_idx,
                                 uint16_t *out_album, uint16_t *out_track)
{
    if (!album_n || album_cnt == 0u) return 0;
    uint32_t rem = global_idx;
    for (uint16_t a = 0u; a < album_cnt; a++) {
        if (rem < (uint32_t)album_n[a]) {
            if (out_album) *out_album = a;
            if (out_track) *out_track = (uint16_t)rem;
            return 1;
        }
        rem -= album_n[a];
    }
    return 0;
}

uint16_t openfw_shuffle_indexed_total(const uint16_t *album_n, uint16_t album_cnt)
{
    if (!album_n || album_cnt == 0u) return 0u;
    uint32_t sum = 0u;
    for (uint16_t i = 0u; i < album_cnt; i++) {
        sum += (uint32_t)album_n[i];
    }
    return (sum > 0xFFFFu) ? 0xFFFFu : (uint16_t)sum;
}

/*
 * Resolve which chapter index to focus upon entering a book/autoplay folder:
 * 1. Explicit non-DONE focus_name (preserves user's backed-out cursor & auto-next).
 * 2. Book summary cur_chapter_1based ONLY when that chapter has mark == UI_MARK_PLAY
 *    (fixes T3-02 while preserving T1-F04-05 when upcoming chapters are UI_MARK_NONE).
 * 3. When focus_name matched a stale UI_MARK_DONE chapter: first UI_MARK_PLAY chapter,
 *    else non-DONE loc_filename, else focus_idx.
 * 4. When focus_name is absent/deleted: non-DONE loc_filename, else first UI_MARK_PLAY,
 *    else loc_filename, else first chapter (0).
 */
int openfw_resolve_book_entry_focus(const ui_file_entry_t *items,
                                    int count,
                                    const char *focus_name,
                                    uint16_t cur_chapter_1based,
                                    const char *loc_filename)
{
    if (!items || count <= 0) {
        return 0;
    }
    int first_chap      = -1;
    int focus_idx       = -1;
    int focus_stem_idx  = -1;
    int sum_idx         = -1;
    int loc_idx         = -1;
    int loc_stem_idx    = -1;
    int first_play_idx  = -1;
    uint16_t chap_num   = 0u;

    for (int i = 0; i < count; i++) {
        if (items[i].is_dir || items[i].is_header || items[i].mark == UI_MARK_SHUFFLE) {
            continue;
        }
        chap_num++;
        if (first_chap < 0) {
            first_chap = i;
        }
        if (focus_name && focus_name[0] != '\0') {
            if (focus_idx < 0 && openfw_browse_eq_ci(items[i].filename, focus_name)) {
                focus_idx = i;
            } else if (focus_stem_idx < 0 &&
                       openfw_is_playable_audio_name(items[i].filename) &&
                       openfw_is_playable_audio_name(focus_name) &&
                       openfw_stem_eq_ci(items[i].filename, focus_name)) {
                focus_stem_idx = i;
            }
        }
        if (sum_idx < 0 && cur_chapter_1based >= 1u && chap_num == cur_chapter_1based) {
            sum_idx = i;
        }
        if (loc_filename && loc_filename[0] != '\0') {
            if (loc_idx < 0 && openfw_browse_eq_ci(items[i].filename, loc_filename)) {
                loc_idx = i;
            } else if (loc_stem_idx < 0 &&
                       openfw_is_playable_audio_name(items[i].filename) &&
                       openfw_is_playable_audio_name(loc_filename) &&
                       openfw_stem_eq_ci(items[i].filename, loc_filename)) {
                loc_stem_idx = i;
            }
        }
        if (first_play_idx < 0 && items[i].mark == UI_MARK_PLAY) {
            first_play_idx = i;
        }
    }
    if (focus_idx < 0) focus_idx = focus_stem_idx;
    if (loc_idx < 0)   loc_idx   = loc_stem_idx;

    if (first_chap < 0) {
        return 0;
    }
    if (focus_idx >= 0 && items[focus_idx].mark != UI_MARK_DONE) {
        return focus_idx;
    }
    if (sum_idx >= 0 && items[sum_idx].mark == UI_MARK_PLAY) {
        return sum_idx;
    }
    if (focus_idx >= 0) {
        if (first_play_idx >= 0) {
            return first_play_idx;
        }
        if (loc_idx >= 0 && items[loc_idx].mark != UI_MARK_DONE) {
            return loc_idx;
        }
        return focus_idx;
    }
    if (loc_idx >= 0 && items[loc_idx].mark != UI_MARK_DONE) {
        return loc_idx;
    }
    if (first_play_idx >= 0) {
        return first_play_idx;
    }
    if (loc_idx >= 0) {
        return loc_idx;
    }
    return first_chap;
}

int openfw_entry_matches_identity(const exfat_entry_t *disk_ent,
                                  const ui_file_entry_t *ui_ent,
                                  const openfw_wav_loc_t *loc)
{
    if (!disk_ent || !ui_ent || !loc || disk_ent->is_dir) {
        return 0;
    }
    if (disk_ent->size > 0xFFFFFFFFULL || (uint32_t)disk_ent->size != loc->size) {
        return 0;
    }
    uint32_t exp_cls = loc->cluster_and_flags & 0x7FFFFFFFu;
    if ((disk_ent->first_cluster & 0x7FFFFFFFu) != exp_cls) {
        return 0;
    }
    rtc_datetime_t disk_dt = openfw_entry_datetime(disk_ent);
    return (openfw_dt_cmp(&disk_dt, &ui_ent->dt) == 0) ? 1 : 0;
}

int openfw_delete_allowed(uint8_t bg_fs_dirty,
                          const char *dir,
                          const char *name,
                          int rec_active,
                          const char *rec_filename)
{
    if (bg_fs_dirty != 0u) {
        return 0;
    }
    if (rec_active && dir && name && rec_filename && rec_filename[0] != '\0' &&
        openfw_browse_eq_ci(dir, "/record") &&
        openfw_browse_eq_ci(rec_filename, name)) {
        return 0;
    }
    return 1;
}
