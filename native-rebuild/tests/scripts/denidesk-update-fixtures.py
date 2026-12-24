"""Generate disposable synthetic update ZIPs and an exact old installation."""
import hashlib
import json
import pathlib
import sys
import zipfile

root = pathlib.Path(sys.argv[1])
root.mkdir()
old = root / "old-template"
old.mkdir()
owned = (
    "LumeShell.exe", "LumeLauncher.exe", "LumeIconHost.exe", "LumeGlass.dll",
    "LumeGlass.NOTICE", "LumeMinimizeHost32.exe", "LumeMinimizeHost64.exe",
    "LumeMinimizeHook32.dll", "LumeMinimizeHook64.dll", "LumeMinimize.NOTICE.md",
    "LumeMinimize.SOURCES.md", "wallpaper-runtime/lume-mpv-stream.dll", "LICENSE",
    "THIRD-PARTY.md", "README.DeniDesk.md", "DeniDeskUpdater.exe", "miniz-LICENSE.txt", "miniz-SOURCES.md",
)
local = ("WebView2Loader.dll", "WebView2-LICENSE.txt", "WebView2-NOTICE.txt",
         "taskbar-runtime/SHA256SUMS.txt")
player = ("wallpaper-runtime/mpv.exe", "wallpaper-runtime/d3dcompiler_43.dll")
ui = ("ui/assets/synthetic.png",)
ui_owned = ("ui/index.html", "ui/bridge.js")
new_payload = {}
old_manifest = dict(version=1, productVersion="0.1.0", commit="a" * 40, files=[])
new_manifest = dict(version=1, productVersion="0.1.1", commit="b" * 40, files=[])

def digest(data):
    return hashlib.sha256(data).hexdigest()

def write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)

def marker(manifest):
    return json.dumps(manifest, separators=(",", ":")).encode("utf-8-sig")

for kind, paths in (("owned", owned), ("local", local), ("player", player),
                    ("ui", ui), ("ui-owned", ui_owned)):
    for name in paths:
        before = ("Synthetic old: " + name).encode()
        after = ("Synthetic new: " + name).encode() if kind in ("owned", "ui-owned") else before
        write(old / name, before)
        if name.startswith("ui/"):
            write(old / ("ui-recovery/" + name[3:]), before)
        old_manifest["files"].append(dict(path=name, kind=kind, sha256=digest(before)))
        new_manifest["files"].append(dict(path=name, kind=kind, sha256=digest(after)))
        if kind in ("owned", "ui-owned"):
            new_payload["payload/" + name] = after
write(old / "denidesk-install.json", marker(old_manifest))

class Streamed:
    """Force ZIP data descriptors as used by GitHub Actions artifact archives."""
    def __init__(self, path): self.file = path.open("wb")
    def write(self, data): return self.file.write(data)
    def tell(self): return self.file.tell()
    def flush(self): self.file.flush()
    def close(self): self.file.close()

cases = {}
def package(name, mutate=None, extra=None):
    manifest = json.loads(json.dumps(new_manifest))
    if mutate: mutate(manifest)
    path = root / (name + ".zip")
    stream = Streamed(path)
    try:
        with zipfile.ZipFile(stream, "w", compression=zipfile.ZIP_DEFLATED) as z:
            z.writestr("preview-manifest.json", marker(manifest))
            z.writestr("Prepare-DeniDesk.ps1", "This is fixture text, never execute it.")
            for key, value in new_payload.items(): z.writestr(key, value)
            if extra: extra(z)
    finally:
        stream.close()
    cases[name] = dict(file=path.name, size=path.stat().st_size, sha256=digest(path.read_bytes()))

package("valid")
package("traversal", extra=lambda z: z.writestr("payload/../escape.txt", "reject"))
package("case-duplicate", extra=lambda z: z.writestr("payload/lumeshell.exe", "reject"))
package("unlisted", extra=lambda z: z.writestr("payload/unexpected.exe", "reject"))
package("wrong-commit", mutate=lambda m: m.update(commit="c"*40))
def wrong_local(m):
    next(f for f in m["files"] if f["path"] == "WebView2Loader.dll")["sha256"] = "0"*64
package("wrong-local", mutate=wrong_local)
def symlink(z):
    entry = zipfile.ZipInfo("payload/synthetic-link")
    entry.create_system = 3
    entry.external_attr = (0o120777 << 16)
    z.writestr(entry, "LumeShell.exe")
package("symlink", extra=symlink)
write(root / "fixtures.json", json.dumps(cases).encode())
