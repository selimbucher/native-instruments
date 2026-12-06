"""Microsoft's VC++ 2013 runtime in place of Wine's, for Guitar Rig 5.

Wine's msvcr120 lacks most of the Concurrency Runtime and Guitar Rig 5 aborts while loading. Its
installer runs the 2013 redistributable, but the msi keeps Wine's msvcr120 (higher version number).
So, like msvcp140.py: copy the DLLs out of the redistributable and force them with DLL overrides.
Not winetricks vcrun2013, that's the msi again (a repair over an installed runtime deleted it).
"""

from __future__ import annotations

import hashlib
import os
import shutil
import subprocess
import tempfile
import urllib.error
from pathlib import Path

from . import config
from .util import download, info
from .wine import Wine

_DLLS = ("msvcr120", "msvcp120")
_OVERRIDE_KEY = r"HKCU\Software\Wine\DllOverrides"
# from the version resource, Wine's builds say "Wine 11.16" there
_MICROSOFT = "Visual Studio".encode("utf-16-le")


def _system32(prefix: Path) -> Path:
    return config.drive_c(prefix) / "windows/system32"


def _is_microsoft(path: Path) -> bool:
    try:
        return _MICROSOFT in path.read_bytes()
    except OSError:
        return False


def _overridden(reg_text: str, dll: str) -> bool:
    """native first in the global DllOverrides key, with or without the *."""
    section = reg_text.split("[Software\\\\Wine\\\\DllOverrides]", 1)
    if len(section) < 2:
        return False
    body = section[1].split("\n[", 1)[0]
    return f'"{dll}"="native' in body or f'"*{dll}"="native' in body


def installed(wine: Wine) -> bool:
    if not all(_is_microsoft(_system32(wine.prefix) / f"{dll}.dll") for dll in _DLLS):
        return False
    reg_text = wine.user_reg_text()
    # user.reg lags behind the live registry by up to a minute
    return all(
        _overridden(reg_text, dll) or wine.reg_query(_OVERRIDE_KEY, dll) == "native,builtin"
        for dll in _DLLS
    )


def _redistributable() -> Path:
    path = config.cache_dir() / "vcredist2013_x64.exe"
    download(config.VCREDIST2013_URL, path, label="VC++ 2013 redistributable")
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if digest != config.VCREDIST2013_SHA256:
        path.unlink()
        raise RuntimeError(f"{config.VCREDIST2013_URL} has the wrong checksum ({digest})")
    return path


def _cabextract(*args: str) -> str:
    # captured, it warns about the inner cabinet's padding even when it works
    result = subprocess.run(["cabextract", *args], capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError(f"cabextract failed: {result.stderr.strip()[-300:]}")
    return result.stdout


def _extract(redist: Path, tmp: Path) -> dict[str, Path]:
    """The bundle is a cabinet, the DLLs sit in an inner one as F_CENTRAL_<dll>_x64."""
    outer = tmp / "bundle"
    _cabextract("-q", "-d", str(outer), str(redist))
    for cab in sorted(outer.iterdir()):
        # not all of them are cabinets, -l fails on those
        listing = subprocess.run(["cabextract", "-l", str(cab)], capture_output=True, text=True)
        if "F_CENTRAL_msvcr120_x64" in listing.stdout:
            _cabextract("-q", "-d", str(tmp / "dlls"), str(cab))
            return {dll: tmp / "dlls" / f"F_CENTRAL_{dll}_x64" for dll in _DLLS}
    raise RuntimeError("no x64 runtime cabinet inside the VC++ 2013 redistributable")


def ensure(wine: Wine, *, quiet: bool = False) -> str | None:
    """Install the runtime if Wine's is in place. Returns a problem description, or None."""
    if installed(wine):
        return None
    system32 = _system32(wine.prefix)
    if not system32.is_dir():
        return "Wine prefix not initialized"
    if not shutil.which("cabextract"):
        return "cabextract not found (needed to unpack the VC++ 2013 redistributable)"
    if not quiet:
        info("installing the VC++ 2013 runtime...")
    try:
        with tempfile.TemporaryDirectory(prefix="ni-wine-vcredist2013-") as tmp_dir:
            for dll, source in _extract(_redistributable(), Path(tmp_dir)).items():
                # a new file, not an overwrite: running plugin hosts have the old one mapped
                with tempfile.NamedTemporaryFile(dir=system32, delete=False) as tmp:
                    tmp.write(source.read_bytes())
                os.chmod(tmp.name, 0o644)
                os.replace(tmp.name, system32 / f"{dll}.dll")
    except (OSError, urllib.error.URLError, RuntimeError) as exc:
        return f"could not install the VC++ 2013 runtime: {exc}"
    for dll in _DLLS:
        if not wine.reg_add(_OVERRIDE_KEY, dll, "native,builtin", kill_on_failure=False):
            return f"could not set the {dll} DLL override"
    return None
