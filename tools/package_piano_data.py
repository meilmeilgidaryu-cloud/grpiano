#!/usr/bin/env python3
"""Compress generated measurement data into ordered, Git-friendly Base64 parts."""
from pathlib import Path
import base64
import zipfile

ROOT = Path(__file__).resolve().parents[1]
DATA_DIR = ROOT / "src" / "data"
ENCODED_DIR = DATA_DIR / "encoded"
ARCHIVE = DATA_DIR / "PianoData.zip"
MANIFEST = ENCODED_DIR / "manifest.txt"
CHUNK_SIZE = 9000

header = DATA_DIR / "PianoData.h"
parts = sorted(DATA_DIR.glob("PianoData.part*.inc"))
if not header.is_file() or not parts:
    raise SystemExit(
        "PianoData.h or generated include fragments are missing; run analyze_piano.py first"
    )

with zipfile.ZipFile(ARCHIVE, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
    archive.write(header, arcname=header.name)
    for part in parts:
        archive.write(part, arcname=part.name)

encoded = base64.b64encode(ARCHIVE.read_bytes()).decode("ascii")
ENCODED_DIR.mkdir(parents=True, exist_ok=True)

# Remove obsolete chunks so the manifest is the unambiguous source of truth.
for stale in ENCODED_DIR.glob("PianoData.zip.*.b64"):
    stale.unlink()

chunk_names = []
for index, start in enumerate(range(0, len(encoded), CHUNK_SIZE)):
    name = f"PianoData.zip.{index:03d}.b64"
    (ENCODED_DIR / name).write_text(
        encoded[start:start + CHUNK_SIZE] + "\n", encoding="ascii"
    )
    chunk_names.append(name)

MANIFEST.write_text("\n".join(chunk_names) + "\n", encoding="ascii")
print(
    f"wrote {len(encoded)} Base64 characters in {len(chunk_names)} chunks "
    f"and updated {MANIFEST.relative_to(ROOT)}"
)
