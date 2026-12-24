#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage SM8850P Adreno 840v2 Turnip Mesa patches into a UniXNU checkout.

Called before `scripts/package.sh --os macos --gpu-backend m2v` so the standard
Format 2 `build-boot-runtime.py` pipeline compiles Mesa Turnip with Adreno 840v2
(chip_id 0x44050a31 / 0x44050a01 -> gpu_id 840, AArch64 `dsb sy` barriers,
A8XX TEX_LINE_OFFSET bit units, sysmem feedback flush, and Gen8 UBWC fixes).
"""
from __future__ import annotations

import argparse
import importlib.util
from pathlib import Path


def load_builder(path: Path):
    spec = importlib.util.spec_from_file_location("baldur_adreno_metal", path)
    if spec is None or spec.loader is None:
        raise SystemExit(f"Failed to load {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--unixnu", type=Path, required=True, help="Path to UniXNU core checkout")
    args = parser.parse_args()

    ux = args.unixnu.expanduser().resolve()
    if not (ux / "scripts/data/adreno-compiler-inputs.json").is_file():
        raise SystemExit(f"Not a UniXNU checkout: {ux}")

    builder_path = Path(__file__).resolve().parent / "build-baldur-adreno-metal.py"
    builder = load_builder(builder_path)
    builder.ensure_mesa_source(ux)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
