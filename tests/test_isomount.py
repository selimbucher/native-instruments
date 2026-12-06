"""The virtdisk shim's hook and the files around it (isomount.py)."""

import os

import pytest

from ni_wine import daemon, isomount

FAKE_7Z = """#!/bin/sh
# stands in for 7z x -y -bd -o<dir> <image>: unpacks one file
for arg; do case "$arg" in -o*) out="${arg#-o}";; esac; done
mkdir -p "$out/Setup" && echo installer > "$out/Setup/Setup PC.exe"
"""


def _prefix(tmp_path, monkeypatch):
    prefix = tmp_path / "prefix"
    (prefix / "drive_c" / "users" / "Public" / "Downloads").mkdir(parents=True)
    (prefix / "dosdevices").mkdir()
    bin_dir = tmp_path / "bin"
    bin_dir.mkdir()
    seven_zip = bin_dir / "7z"
    seven_zip.write_text(FAKE_7Z)
    seven_zip.chmod(0o755)
    monkeypatch.setenv("PATH", f"{bin_dir}:{os.environ['PATH']}")
    monkeypatch.setenv("XDG_STATE_HOME", str(tmp_path / "state"))
    return prefix


def test_attach_unpacks_and_detach_removes(tmp_path, monkeypatch):
    prefix = _prefix(tmp_path, monkeypatch)
    image = prefix / "drive_c/users/Public/Downloads/Product.iso"
    image.write_bytes(b"\0" * 2048)

    assert (
        isomount.iso_hook(prefix, "attach", "42-1", r"C:\users\Public\Downloads\Product.iso") == 0
    )
    unpacked = isomount.unpack_root(prefix) / "42-1"
    assert isomount.result_file("42-1").read_text() == f"OK {unpacked}\n"
    assert (unpacked / "Setup" / "Setup PC.exe").is_file()

    assert isomount.iso_hook(prefix, "detach", "42-1", "") == 0
    assert isomount.result_file("42-1").read_text() == "OK\n"
    assert not unpacked.exists()


def test_attach_reports_a_missing_image(tmp_path, monkeypatch):
    prefix = _prefix(tmp_path, monkeypatch)
    assert isomount.iso_hook(prefix, "attach", "42-2", r"C:\missing.iso") == 1
    answer = isomount.result_file("42-2").read_text()
    assert not answer.startswith("OK") and "missing.iso" in answer


def test_hook_refuses_tokens_that_are_paths(tmp_path, monkeypatch):
    prefix = _prefix(tmp_path, monkeypatch)
    assert isomount.iso_hook(prefix, "detach", "../../x", "") == 1
    assert not list((tmp_path / "state").glob("ni-wine/virtdisk-*.result"))


def test_clear_leftovers_removes_images_and_their_drives(tmp_path, monkeypatch):
    prefix = _prefix(tmp_path, monkeypatch)
    leftover = isomount.unpack_root(prefix) / "7-3"
    leftover.mkdir(parents=True)
    (prefix / "dosdevices" / "e:").symlink_to("../ni-wine-iso/7-3")
    (prefix / "dosdevices" / "c:").symlink_to("../drive_c")
    monkeypatch.setattr(daemon, "running", lambda prefix: False)

    assert isomount.clear_leftovers(prefix) == 1
    assert not leftover.exists()
    assert not (prefix / "dosdevices" / "e:").is_symlink()
    assert (prefix / "dosdevices" / "c:").is_symlink()


def test_clear_leftovers_waits_for_the_daemon(tmp_path, monkeypatch):
    prefix = _prefix(tmp_path, monkeypatch)
    (isomount.unpack_root(prefix) / "7-4").mkdir(parents=True)
    monkeypatch.setattr(daemon, "running", lambda prefix: True)
    assert isomount.clear_leftovers(prefix) == 0
    assert (isomount.unpack_root(prefix) / "7-4").is_dir()


def test_arm_leaves_a_deploying_daemon_alone(tmp_path, monkeypatch):
    prefix = _prefix(tmp_path, monkeypatch)
    monkeypatch.setattr(isomount, "ensure", lambda wine, prefix, quiet: None)
    monkeypatch.setattr(isomount, "loaded_by_daemon", lambda prefix: False)
    monkeypatch.setattr(daemon, "stop", lambda wine, prefix: pytest.fail("stopped the daemon"))

    monkeypatch.setattr(daemon, "deploying", lambda prefix: True)
    assert "still installing" in isomount.arm(None, prefix, may_restart=True)

    monkeypatch.setattr(daemon, "deploying", lambda prefix: False)
    (isomount.unpack_root(prefix) / "7-5").mkdir(parents=True)
    assert "still installing" in isomount.arm(None, prefix, may_restart=True)


def test_crlf_config_is_not_rewritten(tmp_path):
    from ni_wine.msishim import _write_if_changed

    cfg = tmp_path / "virtdisk_shim.cfg"
    assert _write_if_changed(cfg, "hook=x\r\ntimeout=3600\r\n")
    assert cfg.read_bytes() == b"hook=x\r\ntimeout=3600\r\n"
    assert not _write_if_changed(cfg, "hook=x\r\ntimeout=3600\r\n")


def test_shim_config_text(monkeypatch, tmp_path):
    monkeypatch.setenv("XDG_STATE_HOME", str(tmp_path))
    text = isomount._cfg_text()
    assert text.startswith(f"hook={tmp_path}/ni-wine/iso-hook.sh\r\n")
    assert "results=Z:" + str(tmp_path).replace("/", "\\") + "\\ni-wine\r\n" in text
    assert text.endswith("timeout=3600\r\n")
