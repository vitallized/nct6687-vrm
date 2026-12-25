"""Overlay health: is the live DKMS splice and installed payload current?

Read-only. probe() returns an OverlayHealth; the CLI prints it.

References:
- DKMS tree overlay files and nct6687.c are compared to what this process
  would stage (manifest.resolve: running tree, then /usr/local). From the
  checkout that is the checkout; from /usr/local it is the install.
- The /usr/local payload is compared to SOURCE_REPO, or to the running tree
  when source.env has none. So are the pacman hooks in /etc.
- The loaded module is compared to the installed one by build ID. Not by
  srcversion: that ignores the included files, so every VRM version has the
  same one.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path

import nct6687_vrm_overlay_splice as splice
import nct6687_vrm_overlay_tree as tree
import nct6687_vrm_persist as manifest

OK, STALE, MISSING = "ok", "STALE", "missing"


@dataclass(frozen=True)
class FileHealth:
    name: str
    path: Path
    state: str
    detail: str = ""


@dataclass
class OverlayHealth:
    src: Path
    spliced: bool
    expected_extras: list[Path] = field(default_factory=list)
    unexpected_extras: list[Path] = field(default_factory=list)
    tree: list[FileHealth] = field(default_factory=list)
    payload_installed: bool = False
    payload: list[FileHealth] = field(default_factory=list)
    source_env: str | None = None
    module_loaded: bool = False
    # A newer build is installed than the one that is loaded.
    live_module_outdated: bool = False
    live_vrm: str | None = None

    @property
    def tree_ok(self) -> bool:
        return all(f.state == OK for f in self.tree)

    @property
    def payload_ok(self) -> bool:
        return self.payload_installed and all(f.state == OK for f in self.payload)

    @property
    def live_module_stock(self) -> bool:
        """Source is spliced but the loaded .ko has no vrm param."""
        return self.spliced and self.module_loaded and self.live_vrm is None

    @property
    def ok(self) -> bool:
        return (
            self.spliced
            and not self.unexpected_extras
            and self.tree_ok
            and self.payload_ok
            and not self.live_module_stock
            and not self.live_module_outdated
        )


def _compare(name: str, path: Path, reference: Path | None) -> FileHealth:
    if not path.is_file():
        return FileHealth(name, path, MISSING)
    if reference is None:
        return FileHealth(name, path, STALE, "no reference copy")
    if path.resolve() == reference.resolve():
        return FileHealth(name, path, STALE, "no SOURCE_REPO; compared to itself")
    if path.read_bytes() != reference.read_bytes():
        return FileHealth(name, path, STALE, f"differs from {reference}")
    return FileHealth(name, path, OK)


def _reference(name: str, repo: Path, lib: Path) -> Path | None:
    try:
        return manifest.resolve(name, repo=repo, lib=lib)
    except SystemExit:
        return None


def _probe_tree(src: Path, repo: Path, lib: Path) -> list[FileHealth]:
    out = [
        _compare(name, src.parent / name, _reference(name, repo, lib))
        for name in manifest.DKMS_FILES
    ]
    bak = tree.backup_path(src)
    if not bak.is_file():
        out.append(FileHealth(src.name, src, STALE, "no .pre-vrm; hooks not checked"))
        return out
    patch = _reference(manifest.PATCH_NAME, repo, lib)
    try:
        if patch is None:
            raise SystemExit(f"Missing {manifest.PATCH_NAME}")
        want = splice.apply(bak.read_text(), patch)
    except SystemExit as exc:
        out.append(FileHealth(src.name, src, STALE, f"{bak.name}: {exc}"))
        return out
    if src.read_text() != want:
        out.append(
            FileHealth(src.name, src, STALE, f"not the splice patch applied to {bak.name}")
        )
    else:
        out.append(FileHealth(src.name, src, OK))
    return out


def _probe_payload(lib: Path, repo: Path, hook_dir: Path) -> list[FileHealth]:
    reference_root = manifest.source_repo(lib) or repo
    out: list[FileHealth] = []
    for f in manifest.PAYLOAD:
        reference = manifest.locate(reference_root, f.name)
        out.append(_compare(f.name, lib / f.name, reference))
        if f.etc == "hook_dir":
            # The copy in lib is only the source of this one.
            out.append(_compare(str(hook_dir / f.name), hook_dir / f.name, reference))
    return out


def probe(
    src: Path | None = None,
    *,
    repo: Path | None = None,
    lib: Path | None = None,
    hook_dir: Path | None = None,
    sys_module: Path = Path("/sys/module/nct6687"),
) -> OverlayHealth:
    repo = repo or manifest.REPO_ROOT
    lib = lib or manifest.INSTALLED_LIB
    src = src or tree.find_src()
    health = OverlayHealth(src=src, spliced=splice.is_spliced(src.read_text()))
    for p in tree.unowned_toplevel(src.parent):
        (health.expected_extras if tree.is_overlay_extra(p) else health.unexpected_extras).append(p)
    if health.spliced:
        health.tree = _probe_tree(src, repo, lib)
    health.payload_installed = (lib / "nct6687_vrm_dkms_inject.py").is_file()
    if health.payload_installed:
        health.payload = _probe_payload(
            lib, repo, hook_dir or manifest.PersistLayout().hook_dir
        )
    env = lib / "source.env"
    health.source_env = env.read_text().rstrip() if env.is_file() else None
    health.module_loaded = sys_module.is_dir()
    build_id = sys_module / "notes" / ".note.gnu.build-id"
    if build_id.is_file():
        installed = tree.installed_module_bytes()
        # The note in sysfs is the ELF note as it stands in the file.
        health.live_module_outdated = (
            installed is not None and build_id.read_bytes() not in installed
        )
    vrm = sys_module / "parameters" / "vrm"
    if vrm.is_file():
        health.live_vrm = vrm.read_text().strip()
    return health
