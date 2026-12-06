"""`ni doctor`: diagnose and optionally repair the environment.

Dependencies, prefix state, tray tweak, URL handler, browser login prompts,
update leftovers and the NTK daemon (the cause of NA hanging on "Please
grant permission to Native Access to install dependencies").
"""

from __future__ import annotations

import json
import os
import subprocess
from dataclasses import dataclass
from pathlib import Path

from . import (
    config,
    daemon,
    guitarrig,
    hardware,
    isomount,
    kontakt,
    msishim,
    msvcr120,
    powershell,
    urlscheme,
)
from .desktop import ensure_url_handler, scheme_handler_owner
from .launch import clear_updater_residue, native_access_running, ui_scale
from .util import which_first
from .wine import (
    _BUILD_MARKER,
    TRAY_DISABLED_MARKER,
    Wine,
    apply_prefix_tweaks,
    prefix_in_use,
    session_wine,
    wine_build_id,
    wine_version_problem,
)

# Chromium stores "Always allow <origin> to open <scheme> links" per origin
# and scheme in the profile's Preferences JSON. A deny is never stored
# (removed in 2020), so seeding the allow for NI's login origins makes the
# callback open without a prompt. The key is not tamper-protected on Linux,
# just edit it while the browser is closed (it rewrites Preferences every ~10 s).
_NI_LOGIN_ORIGINS = (
    "https://www.native-instruments.com",
    "https://auth.native-instruments.com",
)

_BROWSER_CONFIG_ROOTS: dict[str, str] = {
    "chromium": ".config/chromium",
    "chrome": ".config/google-chrome",
    "brave": ".config/BraveSoftware/Brave-Browser",
    "edge": ".config/microsoft-edge",
    "vivaldi": ".config/vivaldi",
}


@dataclass
class Check:
    label: str
    ok: bool
    detail: str = ""
    required: bool = True

    def render(self) -> str:
        mark = "ok" if self.ok else ("!!" if self.required else "--")
        line = f"  [{mark}] {self.label}"
        if self.detail:
            line += f": {self.detail}"
        return line


def _cmd_version(cmd: str) -> str | None:
    try:
        out = subprocess.run([cmd, "--version"], capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired):
        return None
    lines = out.stdout.strip().splitlines()
    return lines[0] if lines else None


def _dependency_checks(prefix: Path) -> list[Check]:
    deps: list[tuple[str, tuple[str, ...], bool, str]] = [
        ("cabextract", ("cabextract",), True, "unpacks the VC++ redistributable"),
        (
            "7z",
            ("7z", "7zz", "7za"),
            True,
            "reads the MSI inside the Kontakt installer (package: 7zip)",
        ),
        ("msidump", ("msidump",), True, "reads MSI tables (package: msitools)"),
        ("pgrep", ("pgrep",), True, "process checks (package: procps)"),
        ("Xvfb", ("Xvfb",), True, "hides installer windows during setup"),
        ("xdotool", ("xdotool",), False, "repositions off-screen windows on X11 desktops"),
        ("yad/zenity", ("yad", "zenity"), True, "graphical setup progress"),
    ]
    wine = os.environ.get("WINE") or session_wine(prefix) or which_first("wine")
    wine_ok = bool(wine)
    wine_detail = wine or "not found (runs Native Access)"
    if wine:
        build = wine_build_id(wine)
        problem = wine_version_problem(build)
        if problem is None:
            wine_detail = f"{wine} ({build})" if build else wine
        else:
            severity, message = problem
            wine_ok = severity != "error"
            wine_detail = f"{wine}: {message}"
    checks = [Check("wine", wine_ok, wine_detail)]
    winetricks = which_first("winetricks")
    wt_detail = winetricks or (
        "not found (installs vcrun2022/powershell during setup, Debian: enable contrib)"
    )
    if winetricks and (version := _cmd_version(winetricks)):
        # "20260125 - sha256sum: ...", only the date matters
        wt_detail = f"{winetricks} ({version.split(' ')[0]})"
    checks.append(Check("winetricks", bool(winetricks), wt_detail))
    for label, names, required, purpose in deps:
        found = which_first(*names)
        checks.append(Check(label, bool(found), found or f"not found ({purpose})", required))
    return checks


def _prefix_checks(prefix: Path) -> list[Check]:
    if not config.drive_c(prefix).is_dir():
        return [Check(f"Wine prefix at {prefix}", False, "run `ni setup`")]
    return [
        Check(f"Wine prefix at {prefix}", True),
        *_wine_build_checks(prefix),
        *_install_checks(prefix),
        *_daemon_checks(prefix),
        *_kontakt_checks(prefix),
        *_guitar_rig_checks(prefix),
        _hardware_check(prefix),
        *_registry_checks(prefix),
        _residue_check(prefix),
    ]


def _wine_build_checks(prefix: Path) -> list[Check]:
    wow64 = (config.drive_c(prefix) / "windows/syswow64/regedit.exe").is_file()
    checks = [
        Check(
            "32-bit (WoW64) support in the prefix",
            wow64,
            ""
            if wow64
            else "the Wine build that made this prefix has no 32-bit "
            "support, install a WoW64-capable build (Arch: "
            "wine-staging; Debian/Ubuntu: winehq-staging or wine32) "
            "and run `ni reinstall`",
        )
    ]
    try:
        recorded = (prefix / _BUILD_MARKER).read_text().strip()
    except OSError:
        recorded = ""
    if not recorded:
        return checks
    wine = os.environ.get("WINE") or session_wine(prefix) or which_first("wine")
    current = wine_build_id(wine) if wine else None
    matches = current is None or recorded == current
    checks.append(
        Check(
            "prefix Wine build",
            matches,
            recorded
            if matches
            else f"{recorded}, but current Wine is {current}, "
            "the prefix is migrated on next launch",
            required=False,
        )
    )
    return checks


def _install_checks(prefix: Path) -> list[Check]:
    na = config.na_exe(prefix).is_file()
    installed = daemon.installed(prefix)
    registered = daemon.service_registered(prefix)
    checks = [
        Check("Native Access installed", na, "" if na else "run `ni setup`"),
        Check(
            "NTKDaemon installed",
            installed,
            "" if installed else "installed automatically on next `ni launch`",
        ),
        Check(
            f"NTKDaemon service ({daemon.SERVICE}) registered",
            registered,
            "" if registered else "reinstalled automatically on next `ni launch`",
        ),
    ]
    if powershell.pwsh_installed(prefix):
        current = powershell.profile_current(prefix)
        checks.append(
            Check(
                "ni-wine PowerShell profile installed",
                current,
                ""
                if current
                else "the winetricks profile hangs the NA installer and breaks "
                "NA's daemon install, run `ni doctor --fix`",
            )
        )
    runtime = msvcr120.installed(Wine(prefix))
    checks.append(
        Check(
            "VC++ 2013 runtime (msvcr120)",
            runtime,
            ""
            if runtime
            else "Wine's msvcr120 is in place, Guitar Rig 5 aborts while loading, "
            "installed by `ni launch` or `ni doctor --fix`",
            required=False,
        )
    )
    return checks


def _daemon_checks(prefix: Path) -> list[Check]:
    others = daemon.foreign(prefix)
    running = daemon.running(prefix)
    stale = daemon.stale_locks(prefix)
    return [
        Check(
            "no NTK daemon from another prefix",
            not others,
            ""
            if not others
            else "; ".join(f"pid {pid} serves {other}" for pid, other in others)
            + ", Native Access would use that prefix's login, stop it first",
        ),
        Check(
            "no stale NI lock files",
            not stale,
            ""
            if not stale
            else f"{len(stale)} in ProgramData/boost_interprocess make the daemon's "
            "product scan take 15 minutes; removed by the next launch or `ni doctor --fix`",
        ),
        Check(
            "NTK daemon running",
            running,
            ""
            if running
            else "started by `ni launch` (or `ni doctor --fix`), Native "
            "Access hangs on 'grant permission' without it",
            required=False,
        ),
        _iso_check(prefix),
    ]


def _iso_check(prefix: Path) -> Check:
    armed = isomount.current(prefix) and isomount.loaded_by_daemon(prefix) is not False
    return Check(
        "ISO mount shim installed",
        armed,
        ""
        if armed
        else f"{isomount.describe(prefix)}, products shipped as .iso fail with 'error "
        "mounting disk' without it, armed by `ni launch` or `ni doctor --fix`",
        required=False,
    )


def _kontakt_checks(prefix: Path) -> list[Check]:
    installed = config.kontakt8_exe(prefix).is_file()
    checks: list[Check] = []
    if installed:
        registered = kontakt.registry_complete(prefix)
        checks.append(
            Check(
                "Kontakt 8 registered for Native Access",
                registered,
                ""
                if registered
                else "Native Access would show it as not installed after a "
                "refresh, run `ni doctor --fix`",
            )
        )
    hook_ok = msishim.installed(prefix) and msishim.current(prefix)
    checks += [
        Check(
            "Kontakt 8 installed",
            installed,
            "" if installed else "optional, install it in Native Access",
            required=False,
        ),
        Check(
            "Kontakt installer hook (msi shim) installed",
            hook_ok,
            ""
            if hook_ok
            else f"{msishim.describe(prefix)}, Native Access cannot install "
            "Kontakt without it, armed by `native-access` or `ni doctor --fix`",
            required=False,
        ),
    ]
    return checks


def _guitar_rig_checks(prefix: Path) -> list[Check]:
    checks = []
    for version in guitarrig.VERSIONS:
        if not guitarrig.installed(prefix, version):
            continue
        broken = guitarrig.broken_database(prefix, version) is not None
        checks.append(
            Check(
                f"Guitar Rig {version} preset database",
                not broken,
                ""
                if not broken
                else f"half-made by a cut-short first start, Guitar Rig {version} crashes "
                "or imports nothing, run `ni doctor --fix`",
            )
        )
    for toml, plugins in guitarrig.yabridge_groups().items():
        missing = [name for name, group in plugins.items() if not group]
        checks.append(
            Check(
                f"yabridge plugin group for {', '.join(missing or plugins)}",
                not missing,
                ""
                if not missing
                else "a second host process (plugin scan, sandboxed instance, VST2) gets "
                "'another instance appears to be running' and saves no presets, "
                f"added to {toml} by the next `ni launch` or `ni doctor --fix`",
                required=False,
            )
        )
    return checks


def _hardware_check(prefix: Path) -> Check:
    problems = hardware.describe(prefix)
    return Check(
        "NI controller support installed",
        not problems,
        "" if not problems else f"{problems}, installed by `native-access` or `ni doctor --fix`",
        required=False,
    )


def _controller_checks() -> list[Check]:
    controllers = hardware.connected_controllers()
    if not controllers:
        return []
    blocked = [name for name, ok in controllers.items() if not ok]
    detail = ""
    if blocked:
        detail = (
            f"no access to {', '.join(blocked)}, replug it after installing ni-wine "
            "(NixOS: add ni-wine to services.udev.packages)"
        )
    return [Check("NI controllers accessible", not blocked, detail, required=False)]


def _registry_checks(prefix: Path) -> list[Check]:
    try:
        reg_text = (prefix / "user.reg").read_text(errors="replace")
    except OSError:
        reg_text = ""
    tray_off = TRAY_DISABLED_MARKER in reg_text
    scheme = urlscheme.registered(Wine(prefix))
    return [
        Check("tray-icon window disabled", tray_off, "" if tray_off else "run `ni doctor --fix`"),
        Check(
            "native-access:// registered in prefix (Kontakt's Activate button)",
            scheme,
            ""
            if scheme
            else "armed by `native-access` or `ni doctor --fix` "
            "(a fresh registration shows here once Wine has flushed the registry)",
        ),
    ]


def _residue_check(prefix: Path) -> Check:
    updater = config.updater_dir(prefix)
    residue = updater.is_dir() and any(updater.iterdir())
    return Check(
        "no self-update leftovers",
        not residue,
        "" if not residue else "old update downloads waste disk, run `ni doctor --fix`",
        required=False,
    )


def _elevation_check(prefix: Path) -> Check:
    """Does NA's own daemon reinstall work here? Informational, ni-wine keeps
    the daemon running so NA never needs it, but it explains the 'grant
    permission' screen when NA is started some other way."""
    label = "Native Access's own daemon installer (PowerShell elevation) works"
    if not config.na_exe(prefix).is_file():
        return Check(label, True, "skipped, Native Access not installed", required=False)
    outcome = daemon.probe_elevation(Wine(prefix), prefix)
    if outcome is None:
        return Check(label, True, "skipped, needs a terminal", required=False)
    return Check(
        label,
        outcome,
        ""
        if outcome
        else "broken, harmless while ni-wine starts the daemon before "
        "Native Access, `ni doctor --fix` installs the PowerShell profile",
        required=False,
    )


def _scale_check() -> Check:
    scale, source, valid = ui_scale()
    return Check(f"Native Access UI scale {scale:g}", valid, source, required=False)


def _handler_check() -> Check:
    owner = scheme_handler_owner()
    label = "native-access:// URL handler (Linux)"
    if owner is None:
        return Check(label, False, "browser logins cannot reach the app, run `ni doctor --fix`")
    source, handler = owner
    if handler == config.DESKTOP_FILE_NAME:
        return Check(label, True, handler)
    return Check(
        label,
        False,
        f"{handler} owns it (set in {source}), another tool's launcher. The "
        "browser login callback would open Native Access in that Wine prefix, "
        "where there is no NTK daemon and it hangs on 'grant permission', "
        "run `ni doctor --fix`",
    )


# --- Browser login pre-authorization ---------------------------------------


def _default_browser_root() -> tuple[str, Path] | None:
    """Map the xdg default browser to its Chromium config directory."""
    xdg_settings = which_first("xdg-settings")
    if not xdg_settings:
        return None
    result = subprocess.run(
        [xdg_settings, "get", "default-web-browser"],
        capture_output=True,
        text=True,
    )
    desktop_id = result.stdout.strip().lower()
    if not desktop_id:
        return None
    for token in ("brave", "chromium", "chrome", "edge", "vivaldi"):
        if token in desktop_id:
            root = Path.home() / _BROWSER_CONFIG_ROOTS[token]
            if root.is_dir():
                return token, root
            return None
    return None


def _browser_running(root: Path) -> bool:
    lock = root / "SingletonLock"
    try:
        target = os.readlink(lock)
    except OSError:
        return False
    _, _, pid_str = target.rpartition("-")
    try:
        os.kill(int(pid_str), 0)
        return True
    except (ValueError, ProcessLookupError, PermissionError):
        return False


def _allowed_origins(pref_file: Path) -> list[str]:
    try:
        prefs = json.loads(pref_file.read_text())
    except (OSError, json.JSONDecodeError):
        return []
    pairs = prefs.get("protocol_handler", {}).get("allowed_origin_protocol_pairs", {})
    return [
        origin
        for origin, schemes in pairs.items()
        if isinstance(schemes, dict) and schemes.get(config.URL_SCHEME)
    ]


def _seed_allow(pref_file: Path) -> bool:
    """Pre-authorize the NI login origins for our scheme. Returns changed."""
    try:
        text = pref_file.read_text()
        prefs = json.loads(text)
    except (OSError, json.JSONDecodeError):
        return False
    pairs = prefs.setdefault("protocol_handler", {}).setdefault("allowed_origin_protocol_pairs", {})
    changed = False
    for origin in _NI_LOGIN_ORIGINS:
        entry = pairs.setdefault(origin, {})
        if not entry.get(config.URL_SCHEME):
            entry[config.URL_SCHEME] = True
            changed = True
    if changed:
        pref_file.with_name("Preferences.ni-wine-backup").write_text(text)
        pref_file.write_text(json.dumps(prefs, separators=(",", ":")))
    return changed


def _browser_checks(fix: bool) -> list[Check]:
    found = _default_browser_root()
    if found is None:
        return [
            Check(
                "browser login authorization",
                True,
                "default browser is not Chromium-family or not detected, "
                "approve the 'Open Native Access?' prompt manually on login",
                required=False,
            )
        ]
    name, root = found
    pref_file = root / "Default" / "Preferences"
    origins = _allowed_origins(pref_file) if pref_file.is_file() else []

    if all(origin in origins for origin in _NI_LOGIN_ORIGINS):
        return [Check(f"{name}: login callback pre-authorized", True, required=False)]

    if not fix:
        return [
            Check(
                f"{name}: login callback not pre-authorized",
                True,
                "the browser will ask on login, `ni doctor --fix` can pre-authorize it",
                required=False,
            )
        ]

    if _browser_running(root):
        return [
            Check(
                f"{name}: login callback authorization",
                False,
                f"close {name} and re-run `ni doctor --fix`",
                required=False,
            )
        ]
    if pref_file.is_file() and _seed_allow(pref_file):
        return [
            Check(
                f"{name}: login callback pre-authorized",
                True,
                "NI login origins may now open Native Access without asking",
                required=False,
            )
        ]
    return [
        Check(
            f"{name}: login callback authorization",
            False,
            "could not update browser preferences",
            required=False,
        )
    ]


def run_doctor(prefix: Path, *, fix: bool = False) -> int:
    fix_notes: list[Check] = []
    if fix:
        if config.drive_c(prefix).is_dir():
            wine = Wine(prefix)
            problem = hardware.ensure(wine, prefix, quiet=True)
            if problem:
                fix_notes.append(Check("NI controller support", False, problem))
            if apply_prefix_tweaks(wine) and not prefix_in_use(prefix):
                # explorer.exe reads the tray settings at startup only
                wine.kill_server()
            clear_updater_residue(prefix)
            powershell.install_profile(prefix)
            removed = daemon.clear_stale_locks(prefix)
            if removed:
                fix_notes.append(Check(f"removed {removed} stale NI lock file(s)", True))
            problem = daemon.ensure(wine, prefix)
            if problem:
                fix_notes.append(Check("NTK daemon repair", False, problem))
            problem = msishim.ensure(wine, prefix, quiet=True)
            if problem:
                fix_notes.append(Check("Kontakt installer hook", False, problem))
            problem = isomount.arm(
                wine, prefix, may_restart=not native_access_running(), quiet=True
            )
            if problem:
                fix_notes.append(Check("ISO mount shim", False, problem))
            problem = msvcr120.ensure(wine, quiet=True)
            if problem:
                fix_notes.append(Check("VC++ 2013 runtime", False, problem))
            if kontakt.repair_registry(prefix):
                fix_notes.append(Check("Kontakt 8 registry values written", True))
            broken = [v for v in guitarrig.VERSIONS if guitarrig.broken_database(prefix, v)]
            if broken and guitarrig.running(prefix):
                fix_notes.append(
                    Check(
                        "Guitar Rig preset database",
                        False,
                        "Guitar Rig or a DAW is running, close it and re-run `ni doctor --fix`",
                    )
                )
            for version in guitarrig.reset(prefix) if broken else []:
                fix_notes.append(
                    Check(f"removed Guitar Rig {version}'s half-made preset database", True)
                )
            for toml in guitarrig.group_plugins():
                fix_notes.append(Check(f"Guitar Rig plugin groups added to {toml}", True))
        ensure_url_handler(prefix)

    checks = [
        *_dependency_checks(prefix),
        *_prefix_checks(prefix),
        *_controller_checks(),
        *fix_notes,
        _elevation_check(prefix),
        _handler_check(),
        _scale_check(),
        *_browser_checks(fix),
    ]

    print("ni-wine doctor")
    for check in checks:
        print(check.render())

    failures = [c for c in checks if not c.ok and c.required]
    if failures:
        print(
            f"\n{len(failures)} problem(s) found."
            + ("" if fix else " Some are fixable with `ni doctor --fix`.")
        )
        return 1
    print("\nAll good.")
    return 0
