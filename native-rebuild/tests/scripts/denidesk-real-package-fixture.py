"""Generate a simulated next package out of the verified CI output.
Only the fixture version and a README sentence change. Never deploy this ZIP.
"""
import hashlib
import json
import pathlib
import sys
import zipfile

source, output = map(pathlib.Path, sys.argv[1:])
manifest = json.loads((source / "preview-manifest.json").read_text(encoding="utf-8-sig"))
assert manifest["productVersion"] == "0.1.0"
manifest["productVersion"] = "0.1.1"
readme = (source / "payload/README.DeniDesk.md").read_bytes() + b"\nSynthetic CI update fixture (not a release).\n"
next(row for row in manifest["files"] if row["path"] == "README.DeniDesk.md")["sha256"] = hashlib.sha256(readme).hexdigest()
with zipfile.ZipFile(output, "x", compression=zipfile.ZIP_DEFLATED) as z:
    z.writestr("preview-manifest.json", json.dumps(manifest, separators=(",", ":")).encode("utf-8-sig"))
    z.write(source / "Prepare-DeniDesk.ps1", "Prepare-DeniDesk.ps1")
    for row in manifest["files"]:
        if row["kind"] not in ("owned", "ui-owned"):
            continue
        name = "payload/" + row["path"]
        if row["path"] == "README.DeniDesk.md":
            z.writestr(name, readme)
        else:
            z.write(source / name, name)
