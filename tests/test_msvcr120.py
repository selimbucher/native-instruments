"""Detecting Wine's msvcr120 and replacing it (msvcr120.py)."""

from ni_wine import msvcr120

MICROSOFT = b"MZ" + "Microsoft® Visual Studio® 2013".encode("utf-16-le")
WINE = b"MZ" + "Wine 11.16".encode("utf-16-le")

OVERRIDES = (
    "[Software\\\\Wine\\\\DllOverrides] 1796563075\n"
    "#time=1dd85843488a0aa\n"
    '"*msvcp120"="native,builtin"\n'
    '"msvcr120"="native,builtin"\n'
    "\n"
)


class FakeWine:
    def __init__(self, prefix, reg_text=""):
        self.prefix = prefix
        self.reg_text = reg_text
        self.live = {}

    def user_reg_text(self):
        return self.reg_text

    def reg_query(self, key, value):
        return self.live.get(value)

    def reg_add(self, key, value, data, *, kill_on_failure=True):
        self.live[value] = data
        return True


def _prefix(tmp_path, content):
    system32 = tmp_path / "prefix" / "drive_c" / "windows" / "system32"
    system32.mkdir(parents=True)
    for dll in ("msvcr120", "msvcp120"):
        (system32 / f"{dll}.dll").write_bytes(content)
    return tmp_path / "prefix", system32


def test_wine_copies_are_not_installed(tmp_path):
    prefix, _ = _prefix(tmp_path, WINE)
    assert not msvcr120.installed(FakeWine(prefix, OVERRIDES))


def test_microsoft_copies_need_the_overrides(tmp_path):
    prefix, _ = _prefix(tmp_path, MICROSOFT)
    assert msvcr120.installed(FakeWine(prefix, OVERRIDES))
    assert not msvcr120.installed(FakeWine(prefix, ""))


def test_live_registry_covers_a_lagging_user_reg(tmp_path):
    prefix, _ = _prefix(tmp_path, MICROSOFT)
    wine = FakeWine(prefix, "")
    wine.live = {"msvcr120": "native,builtin", "msvcp120": "native,builtin"}
    assert msvcr120.installed(wine)


def test_app_defaults_overrides_do_not_count(tmp_path):
    prefix, _ = _prefix(tmp_path, MICROSOFT)
    app_only = OVERRIDES.replace(
        "Software\\\\Wine\\\\DllOverrides",
        "Software\\\\Wine\\\\AppDefaults\\\\Guitar Rig 5.exe\\\\DllOverrides",
    )
    assert not msvcr120.installed(FakeWine(prefix, app_only))


def test_ensure_replaces_the_files_and_sets_overrides(tmp_path, monkeypatch):
    prefix, system32 = _prefix(tmp_path, WINE)
    staged = tmp_path / "staged"
    staged.mkdir()
    for dll in ("msvcr120", "msvcp120"):
        (staged / f"F_CENTRAL_{dll}_x64").write_bytes(MICROSOFT + dll.encode())
    monkeypatch.setattr(msvcr120.shutil, "which", lambda name: f"/bin/{name}")
    monkeypatch.setattr(msvcr120, "_redistributable", lambda: tmp_path / "redist.exe")
    monkeypatch.setattr(
        msvcr120,
        "_extract",
        lambda redist, tmp: {d: staged / f"F_CENTRAL_{d}_x64" for d in ("msvcr120", "msvcp120")},
    )
    old_inode = (system32 / "msvcr120.dll").stat().st_ino
    wine = FakeWine(prefix)

    assert msvcr120.ensure(wine, quiet=True) is None
    assert (system32 / "msvcr120.dll").read_bytes() == MICROSOFT + b"msvcr120"
    assert (system32 / "msvcr120.dll").stat().st_ino != old_inode  # new file, not an overwrite
    assert wine.live == {"msvcr120": "native,builtin", "msvcp120": "native,builtin"}
    assert msvcr120.installed(wine)
