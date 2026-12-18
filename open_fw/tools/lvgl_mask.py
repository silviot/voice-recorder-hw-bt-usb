"""Generate a type-safe copy of LVGL 9.2.2's software mask callbacks."""
# SPDX-License-Identifier: MIT

import re
import sys
from pathlib import Path
from tempfile import NamedTemporaryFile


def fix_callbacks(source):
    # lv_draw_sw_mask_apply calls through lv_draw_sw_mask_xcb_t (void *).
    # Convert the parameter inside each callback, never the function pointer.
    for kind in ("line", "angle", "radius", "fade", "map"):
        name = f"lv_draw_mask_{kind}"
        param = f"lv_draw_sw_mask_{kind}_param_t"
        signature = rf"({name}\(lv_opa_t [^;{{]+?){param} \* "
        source, decl = re.subn(signature + r"param\);", r"\1void * param);", source)
        source, body = re.subn(signature + r"p\)\n\{",
                               rf"\1void * param)\n{{\n    {param} * p = param;", source)
        cast = f"(lv_draw_sw_mask_xcb_t){name};"
        if decl != 1 or body != 1 or source.count(cast) != 1:
            raise ValueError(f"Unexpected LVGL source for {name}, review mask callback fix")
        source = source.replace(cast, f"{name};")
    # The generated file lives in draw/openfw alongside draw/sw.
    return source.replace('#include "lv_draw_sw_mask_private.h"',
                          '#include "../sw/lv_draw_sw_mask_private.h"')


if __name__ == "__main__":
    src, dst = map(Path, sys.argv[1:])
    fixed = fix_callbacks(src.read_text())
    dst.parent.mkdir(parents=True, exist_ok=True)
    with NamedTemporaryFile("w", dir=dst.parent, delete=False) as tmp:
        tmp.write(fixed)
    Path(tmp.name).replace(dst)
