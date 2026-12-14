"""Host-only manager regression tests; never opens a real serial port."""
import contextlib
import io
import json
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

import air_manager as manager


class ManagerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.settings = manager.Settings(self.root / "settings.json")
        self.dev = manager.Device("COM4", "USB JTAG", 0x303A, 0x1001, "ABC")

    def make_build(self):
        root = self.root / "build-test"
        root.mkdir()
        for directory in ("bootloader", "partition_table"):
            (root / directory).mkdir()
        entries = b"".join(struct.pack("<HBBII16sI", 0x50AA, kind, subtype, offset, size, name, 0)
            for kind, subtype, offset, size, name in [
                (1, 2, 0x9000, 0x6000, b"nvs"),
                (1, 1, 0xF000, 0x1000, b"phy_init"),
                (0, 0, 0x10000, 0x300000, b"factory")])
        (root / "partition_table/partition-table.bin").write_bytes(entries.ljust(3072, b"\xff"))
        (root / "bootloader/bootloader.bin").write_bytes(b"B" * 1024)
        (root / "luma_air.bin").write_bytes(b"A" * 8192)
        metadata = {"project_name": "luma_air", "target": "esp32c3"}
        (root / "project_description.json").write_text(json.dumps(metadata))
        manifest = {"extra_esptool_args": {"chip": "esp32c3"},
                    "flash_settings": {"flash_mode": "dio", "flash_size": "4MB", "flash_freq": "80m"},
                    "flash_files": {"0x0": "bootloader/bootloader.bin", "0x8000": "partition_table/partition-table.bin",
                                    "0x10000": "luma_air.bin"}}
        for name, offset, filename in (("bootloader", "0x0", "bootloader/bootloader.bin"),
                                      ("app", "0x10000", "luma_air.bin"),
                                      ("partition-table", "0x8000", "partition_table/partition-table.bin")):
            manifest[name] = {"offset": offset, "file": filename, "encrypted": "false"}
        (root / "flasher_args.json").write_text(json.dumps(manifest))
        self.settings.data["build_dir"] = str(root)
        return root, manifest

    def edit_manifest(self, root, data):
        (root / "flasher_args.json").write_text(json.dumps(data))

    def test_alias_follows_usb_serial_across_port_change(self):
        other = manager.Device("/dev/cu.usbmodem7", vid=0x303A, pid=0x1001, serial="ABC")
        with contextlib.redirect_stdout(io.StringIO()):
            manager.rename(self.settings, self.dev, "书房 Air")
        loaded = manager.Settings(self.settings.path)
        self.assertEqual(loaded.data["aliases"][other.identity], "书房 Air")
        self.assertEqual(manager.resolve_device(self.dev, [other]), other)

    def test_missing_and_ambiguous_devices_are_rejected(self):
        for devices in ([], [self.dev, self.dev]):
            with self.assertRaises(manager.ManagerError):
                manager.resolve_device(self.dev, devices)

    def test_no_serial_alias_is_scoped_to_port(self):
        a = manager.Device("COM1", vid=0x1234, pid=1)
        b = manager.Device("COM2", vid=0x1234, pid=1)
        self.assertNotEqual(a.identity, b.identity)

    def test_filters_combine_name_vid_pid_and_esp(self):
        aliases = {self.dev.identity: "书房 Air"}
        devices = [self.dev, manager.Device("COM5", "CH340", 0x1A86, 0x7523, "XYZ")]
        self.assertEqual(manager.filter_devices(devices, aliases, "书房 abc", 0x303A, 0x1001, True), [self.dev])
        self.assertEqual(manager.filter_devices(devices, aliases, "书房", 0x1A86), [])
        self.assertEqual(len(manager.filter_devices(devices, aliases)), 2)

    def test_corrupt_settings_not_overwritten(self):
        self.settings.path.write_text("{")
        with self.assertRaises(manager.ManagerError):
            manager.Settings(self.settings.path)
        self.assertEqual(self.settings.path.read_text(), "{")

    def test_plan_default_only_app_and_full_exact_three(self):
        root, _ = self.make_build()
        self.assertEqual([i.offset for i in manager.load_plan(root).images], [0x10000])
        self.assertEqual([i.offset for i in manager.load_plan(root, True).images], [0, 0x8000, 0x10000])

    def test_reject_other_project(self):
        root, _ = self.make_build()
        (root / "project_description.json").write_text('{"target":"esp32s3","project_name":"luma_remote"}')
        with self.assertRaises(manager.ManagerError):
            manager.load_plan(root)

    def test_reject_unknown_nvs_write(self):
        root, manifest = self.make_build()
        manifest["flash_files"]["0x9000"] = "nvs.bin"
        self.edit_manifest(root, manifest)
        with self.assertRaises(manager.ManagerError):
            manager.load_plan(root, True)

    def test_reject_paths_escaping_build(self):
        root, manifest = self.make_build()
        (root.parent / "outside.bin").write_bytes(b"outside")
        manifest["app"]["file"] = "../outside.bin"
        self.edit_manifest(root, manifest)
        with self.assertRaises(manager.ManagerError):
            manager.load_plan(root)

    def test_reject_oversized_app(self):
        root, _ = self.make_build()
        (root / "luma_air.bin").write_bytes(b"x" * (0x300000 + 1))
        with self.assertRaises(manager.ManagerError):
            manager.load_plan(root)

    def test_reject_bootloader_overlapping_nvs(self):
        root, _ = self.make_build()
        (root / "bootloader/bootloader.bin").write_bytes(b"x" * 0xA000)
        with self.assertRaises(manager.ManagerError):
            manager.load_plan(root, True)

    def test_reject_encrypted_images(self):
        root, manifest = self.make_build()
        manifest["app"]["encrypted"] = "true"
        self.edit_manifest(root, manifest)
        with self.assertRaises(manager.ManagerError):
            manager.load_plan(root)

    def test_esptool_versions_generate_supported_spelling(self):
        tools = manager.Toolchain(self.settings)
        for version in (4, 5):
            tools._esptool_major = version
            args = tools.esp_args("COM4", "write_flash", ["--flash_mode", "dio", "0x10000", "a_b.bin"])
            self.assertIn("write-flash" if version == 5 else "write_flash", args)
            self.assertIn("default-reset" if version == 5 else "default_reset", args)
            self.assertIn("a_b.bin", args)
            self.assertNotIn("--force", args)

    def test_bash_passes_untrusted_paths_as_arguments(self):
        tools = manager.Toolchain(self.settings)
        idf = self.root / "idf $(touch bad) ' spaces"
        idf.mkdir()
        (idf / "export.sh").touch()
        with patch.object(tools, "idf_path", return_value=idf):
            cmd = tools.shell_command(["python", "file;not-shell.py"], windows=False)
        self.assertEqual(cmd[-3:], [str(idf), "python", "file;not-shell.py"])
        self.assertNotIn(str(idf), cmd[2])

    def test_powershell_quotes_literals(self):
        self.assertEqual(manager.ps_quote("a'b$()``"), "'a''b$()``'")
        tools = manager.Toolchain(self.settings)
        (self.root / "export.ps1").touch()
        with patch.object(tools, "idf_path", return_value=self.root):
            cmd = tools.shell_command(["python", "a'b$().py"], windows=True)
        self.assertIn("'a''b$().py'", cmd[-1])

    def test_build_does_not_flash_and_clears_dev_defaults(self):
        tools = manager.Toolchain(self.settings)
        with patch.object(tools, "idf_path", return_value=self.root), patch.object(tools, "run") as run:
            with contextlib.redirect_stdout(io.StringIO()):
                manager.build(self.settings, tools)
        args = run.call_args.args[0]
        self.assertEqual(args[-1], "build")
        self.assertIn("AIR_DEV_CONFIG=", args)
        self.assertTrue(any("build-manager" in arg for arg in args))
        self.assertNotIn("flash", args)

    def test_flash_cancel_never_starts_tools(self):
        self.make_build()
        tools = manager.Toolchain(self.settings)
        with patch.object(manager, "scan_devices", return_value=[self.dev]), \
             patch.object(manager, "confirm", return_value=False), patch.object(tools, "run") as run, \
             contextlib.redirect_stdout(io.StringIO()):
            manager.flash(self.settings, tools, self.dev)
        run.assert_not_called()

    def test_app_flash_checks_partition_before_write(self):
        root, _ = self.make_build()
        tools = manager.Toolchain(self.settings)
        tools._esptool_major = 5
        calls = []
        def run(args, **kwargs):
            calls.append(args)
            if "read-flash" in args:
                Path(args[-1]).write_bytes((root / "partition_table/partition-table.bin").read_bytes())
            if "write-flash" in args:
                # The write uses a frozen copy, not a build being concurrently edited.
                self.assertNotEqual(Path(args[-1]).parent, root)
                self.assertEqual(Path(args[-1]).read_bytes(), b"A" * 8192)
        with patch.object(manager, "scan_devices", return_value=[self.dev]), \
             patch.object(manager, "confirm", return_value=True), patch.object(tools, "run", side_effect=run), \
             contextlib.redirect_stdout(io.StringIO()):
            manager.flash(self.settings, tools, self.dev)
        self.assertEqual(len(calls), 2)
        self.assertIn("read-flash", calls[0])
        self.assertIn("write-flash", calls[1])
        self.assertIn("no-reset", calls[1])

    def test_partition_mismatch_never_writes(self):
        self.make_build()
        tools = manager.Toolchain(self.settings)
        tools._esptool_major = 4
        calls = []
        def run(args, **kwargs):
            calls.append(args)
            Path(args[-1]).write_bytes(b"wrong partitions")
        with patch.object(manager, "scan_devices", return_value=[self.dev]), \
             patch.object(manager, "confirm", return_value=True), patch.object(tools, "run", side_effect=run), \
             contextlib.redirect_stdout(io.StringIO()), self.assertRaises(manager.ManagerError):
            manager.flash(self.settings, tools, self.dev)
        self.assertEqual(len(calls), 1)
        self.assertIn("read_flash", calls[0])

    def test_target_port_change_after_confirmation_cancels(self):
        self.make_build()
        changed = manager.Device("COM7", vid=0x303A, pid=0x1001, serial="ABC")
        tools = manager.Toolchain(self.settings)
        with patch.object(manager, "scan_devices", side_effect=[[self.dev], [changed]]), \
             patch.object(manager, "confirm", return_value=True), patch.object(tools, "run") as run, \
             contextlib.redirect_stdout(io.StringIO()), self.assertRaises(manager.ManagerError):
            manager.flash(self.settings, tools, self.dev)
        run.assert_not_called()

    def test_cli_menu_quit_does_not_scan_or_open_device(self):
        with patch("builtins.input", return_value="0"), patch.object(manager, "scan_devices") as scan, \
             contextlib.redirect_stdout(io.StringIO()):
            result = manager.main(["--config", str(self.settings.path)])
        self.assertEqual(result, 0)
        scan.assert_not_called()

    def test_status_reads_only_requested_marker_and_closes_port(self):
        class Port:
            def __init__(self):
                self.lines = iter([b"boot log\n", b"AIRCFG:STATUS wifi=1 ip=192.168.1.2\n"])
                self.writes = []
            def reset_input_buffer(self): pass
            def write(self, data): self.writes.append(data)
            def flush(self): pass
            def readline(self): return next(self.lines)
        port = Port()
        closed = []
        @contextlib.contextmanager
        def opened(device):
            try: yield port
            finally: closed.append(True)
        with patch.object(manager, "open_serial", opened):
            result = manager.firmware_command(self.dev, b"STATUS", b"AIRCFG:STATUS")
        self.assertIn("wifi=1", result)
        self.assertEqual(port.writes, [b"STATUS\n"])
        self.assertEqual(closed, [True])

    def test_status_timeout_does_not_retry_or_reset(self):
        class Port:
            def __init__(self): self.writes = []
            def reset_input_buffer(self): pass
            def write(self, data): self.writes.append(data)
            def flush(self): pass
        port = Port()
        with patch.object(manager, "open_serial", return_value=contextlib.nullcontext(port)), \
             patch.object(manager.time, "monotonic", side_effect=[0, 7]), \
             self.assertRaises(manager.ManagerError):
            manager.firmware_command(self.dev, b"STATUS", b"AIRCFG:STATUS")
        self.assertEqual(port.writes, [b"STATUS\n"])

    def test_status_propagates_firmware_rejection(self):
        from unittest.mock import Mock
        port = Mock()
        port.readline.return_value = b"AIRCFG:ERR unavailable"
        with patch.object(manager, "open_serial", return_value=contextlib.nullcontext(port)), \
             self.assertRaisesRegex(manager.ManagerError, "unavailable"):
            manager.firmware_command(self.dev, b"STATUS", b"AIRCFG:STATUS")

    def test_flash_aborts_if_image_changes_during_confirmation(self):
        root, _ = self.make_build()
        tools = manager.Toolchain(self.settings)
        def approve(*args):
            (root / "luma_air.bin").write_bytes(b"changed")
            return True
        with patch.object(manager, "scan_devices", return_value=[self.dev]), \
             patch.object(manager, "confirm", side_effect=approve), patch.object(tools, "run") as run, \
             contextlib.redirect_stdout(io.StringIO()), self.assertRaises(manager.ManagerError):
            manager.flash(self.settings, tools, self.dev)
        run.assert_not_called()


if __name__ == "__main__":
    unittest.main()
