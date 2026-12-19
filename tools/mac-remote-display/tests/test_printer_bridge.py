"""Unit tests for the macOS CUPS printer bridge sample."""

import importlib.util
from pathlib import Path
import subprocess
import unittest


MODULE_PATH = Path(__file__).parents[1] / "printer-bridge.py"
SPEC = importlib.util.spec_from_file_location("printer_bridge", MODULE_PATH)
PRINTER_BRIDGE = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(PRINTER_BRIDGE)


class FakeCommandRunner:
    """Return deterministic lpstat and lp results for bridge tests."""

    def __init__(self):
        self.calls = []

    def __call__(self, command, data=None):
        self.calls.append((command, data))
        if command == ["/usr/bin/lpstat", "-v"]:
            return subprocess.CompletedProcess(command, 0, b"device for Office: usb://Example/Printer\ndevice for Network: ipp://printer.local/ipp\n", b"")
        if command == ["/usr/bin/lpstat", "-p"]:
            return subprocess.CompletedProcess(command, 0, b"printer Network is idle. enabled since today\nprinter Office is idle. enabled since today\n", b"")
        if command[0] == "/usr/bin/lp":
            return subprocess.CompletedProcess(command, 0, b"request id is Network-42 (1 file(s))\n", b"")
        raise AssertionError(f"unexpected command {command}")


class PrinterBridgeTest(unittest.TestCase):
    """Verify enumeration, stable IDs and safe PDF submission."""

    def test_list_printers_hides_device_uri_and_is_stable(self):
        runner = FakeCommandRunner()
        first = PRINTER_BRIDGE.list_printers(runner)
        second = PRINTER_BRIDGE.list_printers(runner)
        self.assertEqual(first, second)
        self.assertEqual([printer["name"] for printer in first["printers"]], ["Network", "Office"])
        self.assertNotIn("ipp://printer.local/ipp", str(first))
        self.assertNotIn("usb://Example/Printer", str(first))

    def test_submit_pdf_uses_queue_name_and_stdin(self):
        runner = FakeCommandRunner()
        printers = PRINTER_BRIDGE.list_printers(runner)
        printer_id = printers["printers"][0]["id"]
        result = PRINTER_BRIDGE.submit_pdf(printer_id, b"%PDF-1.7\nbody", "report.pdf", runner)
        self.assertIn("Network-42", result)
        command, data = runner.calls[-1]
        self.assertEqual(command[:4], ["/usr/bin/lp", "-d", "Network", "-t"])
        self.assertEqual(data, b"%PDF-1.7\nbody")
        self.assertIn("document-format=application/pdf", command)

    def test_submit_pdf_rejects_non_pdf_before_enumeration(self):
        runner = FakeCommandRunner()
        with self.assertRaisesRegex(PRINTER_BRIDGE.PrinterBridgeError, "PDF data"):
            PRINTER_BRIDGE.submit_pdf("printer-id", b"plain text", "report.txt", runner)
        self.assertEqual(runner.calls, [])

    def test_submit_pdf_rejects_path_like_title(self):
        runner = FakeCommandRunner()
        printer_id = PRINTER_BRIDGE.list_printers(runner)["printers"][0]["id"]
        with self.assertRaisesRegex(PRINTER_BRIDGE.PrinterBridgeError, "document_name"):
            PRINTER_BRIDGE.submit_pdf(printer_id, b"%PDF-1.7\nbody", "../report.pdf", runner)

    def test_command_failure_contains_stderr(self):
        def failing_runner(command, data=None):
            return subprocess.CompletedProcess(command, 1, b"", b"cups unavailable")

        with self.assertRaisesRegex(PRINTER_BRIDGE.PrinterBridgeError, "cups unavailable"):
            PRINTER_BRIDGE.list_printers(failing_runner)


if __name__ == "__main__":
    unittest.main()
