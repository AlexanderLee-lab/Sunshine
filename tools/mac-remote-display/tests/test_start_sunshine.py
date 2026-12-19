"""Unit tests for the macOS Sunshine startup shell."""
import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock


MODULE_PATH = Path(__file__).parents[1] / "start-sunshine.py"
SPEC = importlib.util.spec_from_file_location("start_sunshine", MODULE_PATH)
START_SUNSHINE = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(START_SUNSHINE)


class StartupShellTest(unittest.TestCase):
    """Verify process ownership and the launch lock without starting Sunshine."""

    def test_command_executable_handles_quoted_command(self):
        command = '"/Applications/Sunshine.app/Contents/MacOS/Sunshine" config output_name=5'
        self.assertEqual(START_SUNSHINE._command_executable(command), START_SUNSHINE.SUNSHINE)

    def test_base_port_defaults_when_unset_or_out_of_range(self):
        with tempfile.TemporaryDirectory() as directory:
            config = Path(directory) / "sunshine.conf"
            with mock.patch.object(START_SUNSHINE, "CONFIG", config):
                self.assertEqual(START_SUNSHINE._base_port(), 47989)
                config.write_text("# port = 48989\nport = 65515\n", encoding="utf-8")
                self.assertEqual(START_SUNSHINE._base_port(), 47989)

    def test_listener_ports_follow_the_first_configured_base_port(self):
        with tempfile.TemporaryDirectory() as directory:
            config = Path(directory) / "sunshine.conf"
            config.write_text(" port = 48989 # custom\nport = 47989\n", encoding="utf-8")
            with mock.patch.object(START_SUNSHINE, "CONFIG", config):
                with mock.patch.object(START_SUNSHINE, "_listening_processes", return_value=[]) as listening:
                    self.assertEqual(START_SUNSHINE._port_owners(), [])
            self.assertEqual(listening.call_args_list, [
                mock.call(49010), mock.call(48989), mock.call(48990), mock.call(48984)
            ])

    @mock.patch.object(START_SUNSHINE, "_acquire_launch_lock", return_value=None)
    @mock.patch.object(os, "umask")
    @mock.patch.object(sys, "argv", ["start-sunshine.py"])
    @mock.patch("builtins.print")
    def test_launch_enables_headless_adaptation_unless_disabled(self, _print, _umask, _lock):
        with mock.patch.dict(os.environ, clear=True):
            START_SUNSHINE.main()
            self.assertEqual(os.environ["SUNSHINE_HEADLESS_ADAPTIVE"], "1")
        with mock.patch.dict(os.environ, {"SUNSHINE_HEADLESS_ADAPTIVE": "0"}):
            START_SUNSHINE.main()
            self.assertEqual(os.environ["SUNSHINE_HEADLESS_ADAPTIVE"], "0")

    @mock.patch.object(START_SUNSHINE, "_shell_tray_overrides", return_value=[])
    @mock.patch.object(START_SUNSHINE, "_sunshine_port_owner", return_value=None)
    @mock.patch.object(START_SUNSHINE, "_acquire_launch_lock", return_value=3)
    @mock.patch.object(os, "umask")
    @mock.patch.object(sys, "argv", ["start-sunshine.py"])
    @mock.patch("builtins.print")
    def test_main_display_launch_needs_no_screen_and_no_fixed_id(self, _print, _umask, _lock, _owner, _tray):
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory) / "sunshine_state.json"
            state.write_text(json.dumps({"username": "u", "password": "p"}), encoding="utf-8")
            with mock.patch.object(START_SUNSHINE, "STATE", state), \
                 mock.patch.dict(os.environ, clear=True), \
                 mock.patch.object(START_SUNSHINE.subprocess, "check_output") as listing, \
                 mock.patch.object(os, "execv") as execv:
                START_SUNSHINE.main()
                self.assertEqual(os.environ["SUNSHINE_ON_DEMAND_DISPLAY"], "1")
        listing.assert_not_called()
        arguments = execv.call_args.args[1]
        self.assertFalse(any(argument.startswith("output_name=") for argument in arguments))

    def test_control_shell_owns_the_menu_bar_only_when_installed(self):
        with tempfile.TemporaryDirectory() as directory:
            executable = Path(directory) / "SunshineShell"
            with mock.patch.object(START_SUNSHINE, "SHELL_EXECUTABLE", executable):
                self.assertEqual(START_SUNSHINE._shell_tray_overrides(), [])
                executable.touch(mode=0o700)
                self.assertEqual(START_SUNSHINE._shell_tray_overrides(), ["system_tray=disabled"])

    @mock.patch.object(START_SUNSHINE, "_process_command", return_value=START_SUNSHINE.SUNSHINE + " config")
    @mock.patch.object(START_SUNSHINE, "_listening_processes", return_value=[1234])
    def test_sunshine_listener_is_reused(self, _listening, _command):
        owner = START_SUNSHINE._sunshine_port_owner()
        self.assertEqual(owner["pid"], 1234)

    @mock.patch.object(START_SUNSHINE, "_process_command", return_value="/usr/bin/python3 unrelated.py")
    @mock.patch.object(START_SUNSHINE, "_listening_processes", return_value=[4321])
    def test_unrelated_listener_is_reported(self, _listening, _command):
        with self.assertRaisesRegex(RuntimeError, "already occupied"):
            START_SUNSHINE._sunshine_port_owner()

    def test_launch_lock_is_exclusive_and_non_cloexec(self):
        with tempfile.TemporaryDirectory() as directory:
            old_base, old_lock = START_SUNSHINE.BASE, START_SUNSHINE.LOCK
            START_SUNSHINE.BASE = Path(directory)
            START_SUNSHINE.LOCK = Path(directory) / "launch.lock"
            try:
                first = START_SUNSHINE._acquire_launch_lock()
                self.assertIsNotNone(first)
                flags = START_SUNSHINE.fcntl.fcntl(first, START_SUNSHINE.fcntl.F_GETFD)
                self.assertEqual(flags & START_SUNSHINE.fcntl.FD_CLOEXEC, 0)
                self.assertIsNone(START_SUNSHINE._acquire_launch_lock())
                START_SUNSHINE.fcntl.flock(first, START_SUNSHINE.fcntl.LOCK_UN)
                START_SUNSHINE.os.close(first)
            finally:
                START_SUNSHINE.BASE, START_SUNSHINE.LOCK = old_base, old_lock

    @mock.patch.object(START_SUNSHINE, "_sunshine_port_owner", return_value={"pid": 99, "port": 48010, "command": START_SUNSHINE.SUNSHINE})
    def test_status_is_machine_readable(self, _owner):
        with mock.patch("builtins.print") as printer:
            START_SUNSHINE._status()
        payload = json.loads(printer.call_args.args[0])
        self.assertEqual(payload["pid"], 99)
        self.assertTrue(payload["running"])

    def test_listening_processes_uses_nonblocking_lsof_and_handles_timeout(self):
        with mock.patch.object(START_SUNSHINE.subprocess, "run") as run_mock:
            run_mock.return_value = mock.Mock(stdout="123\n")
            self.assertEqual(START_SUNSHINE._listening_processes(48990), [123])
            cmd = run_mock.call_args.args[0]
            self.assertIn("-b", cmd)
            self.assertEqual(run_mock.call_args.kwargs["timeout"], 3.0)

        with mock.patch.object(
            START_SUNSHINE.subprocess,
            "run",
            side_effect=START_SUNSHINE.subprocess.TimeoutExpired(cmd="lsof", timeout=3.0),
        ):
            self.assertEqual(START_SUNSHINE._listening_processes(48990), [])

    @mock.patch.object(START_SUNSHINE, "_sunshine_port_owner", return_value=None)
    @mock.patch.object(START_SUNSHINE, "_port_accepts_tcp", return_value=True)
    @mock.patch.object(START_SUNSHINE, "_base_port", return_value=48989)
    def test_status_falls_back_to_tcp_probe_when_lsof_returns_none(self, _base, _tcp, _owner):
        with mock.patch("builtins.print") as printer:
            START_SUNSHINE._status()
        payload = json.loads(printer.call_args.args[0])
        self.assertTrue(payload["running"])
        self.assertEqual(payload["port"], 48990)


if __name__ == "__main__":
    unittest.main()
