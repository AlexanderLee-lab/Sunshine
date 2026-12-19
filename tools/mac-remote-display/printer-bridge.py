#!/usr/bin/env python3
"""List macOS CUPS queues and submit a PDF through the local IPP print system."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys


PROTOCOL_VERSION = 1
MAX_JOB_SIZE = 64 * 1024 * 1024
MAX_CHUNK_SIZE = 4 * 1024 * 1024
PDF_FORMAT = "application/pdf"
DEVICE_LINE = re.compile(r"^device for (.+): (.+)$")
PRINTER_LINE = re.compile(r"^printer (\S+) (.+)$")


class PrinterBridgeError(RuntimeError):
    """Raised when the local print system cannot satisfy a bridge request."""


def _run(command, data=None):
    """Run a local print-system command and return its completed process."""
    environment = os.environ.copy()
    environment["LC_ALL"] = "C"
    environment["LANG"] = "C"
    return subprocess.run(command, input=data, capture_output=True, check=False, env=environment)


def _printer_id(queue_name, device_uri):
    """Return the stable opaque ID shared with the C++ protocol model."""
    identity = f"{queue_name}\n{device_uri}".encode("utf-8")
    return "printer-" + hashlib.sha256(identity).hexdigest()


def _queue_state(description):
    """Translate the short lpstat description into a protocol state."""
    lowered = description.lower()
    if "disabled" in lowered:
        return "stopped", False
    if "printing" in lowered:
        return "printing", True
    if "idle" in lowered:
        return "idle", True
    return "unknown", False


def _parse_device_line(line):
    """Parse English or localized lpstat device output."""
    match = DEVICE_LINE.match(line)
    if match:
        return match.group(1), match.group(2).strip()
    localized = re.match(r"^用于(.+?)的设备[:：]\s*(.+)$", line)
    if localized:
        return localized.group(1), localized.group(2).strip()
    return None


def _parse_printer_line(line):
    """Parse English or localized lpstat printer state output."""
    match = PRINTER_LINE.match(line)
    if match:
        return match.group(1), _queue_state(match.group(2))
    localized = re.match(r"^打印机(\S+?)(闲置|停用|停止|正在打印).*", line)
    if localized:
        state = "stopped" if localized.group(2) in {"停用", "停止"} else "printing" if localized.group(2) == "正在打印" else "idle"
        return localized.group(1), (state, state != "stopped")
    return None


def _check_command(result, command):
    """Raise a user-facing error when a print-system command fails."""
    if result.returncode != 0:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        raise PrinterBridgeError(f"{command[0]} failed: {detail or 'unknown error'}")


def list_printers(run_command=_run):
    """Read local CUPS queues and return a protocol printer list message."""
    devices = run_command(["/usr/bin/lpstat", "-v"])
    _check_command(devices, ["lpstat"])
    states = run_command(["/usr/bin/lpstat", "-p"])
    _check_command(states, ["lpstat"])

    device_by_queue = {}
    for line in devices.stdout.decode("utf-8", errors="replace").splitlines():
        parsed = _parse_device_line(line.strip())
        if parsed:
            device_by_queue[parsed[0]] = parsed[1]

    state_by_queue = {}
    for line in states.stdout.decode("utf-8", errors="replace").splitlines():
        parsed = _parse_printer_line(line.strip())
        if parsed:
            state_by_queue[parsed[0]] = parsed[1]

    printers = []
    for queue_name, device_uri in sorted(device_by_queue.items()):
        state, accepting = state_by_queue.get(queue_name, ("unknown", False))
        printers.append({
            "id": _printer_id(queue_name, device_uri),
            "name": queue_name,
            "transport": "ipp",
            "state": state,
            "accepting_jobs": accepting,
            "formats": [PDF_FORMAT],
        })
    if len(printers) > 64:
        raise PrinterBridgeError("local print system returned more than 64 queues")
    return {
        "version": PROTOCOL_VERSION,
        "type": "printers",
        "transport": "ipp",
        "printers": printers,
    }


def _validate_document_name(document_name):
    """Validate a user-visible title before passing it to lp."""
    if not document_name or len(document_name) > 255 or "/" in document_name or "\\" in document_name or any(ord(character) < 0x20 or ord(character) == 0x7f for character in document_name):
        raise PrinterBridgeError("document_name must contain 1..255 characters")
    return document_name


def _find_printer(printers, printer_id):
    """Find a printer in a protocol list by its opaque ID."""
    for printer in printers["printers"]:
        if printer["id"] == printer_id:
            return printer
    raise PrinterBridgeError("printer_id is not available in the current printer list")


def submit_pdf(printer_id, pdf, document_name, run_command=_run):
    """Submit one PDF to a current local CUPS queue through lp."""
    if not isinstance(pdf, bytes) or not pdf.startswith(b"%PDF-"):
        raise PrinterBridgeError("the first bridge implementation accepts PDF data only")
    if not pdf or len(pdf) > MAX_JOB_SIZE:
        raise PrinterBridgeError("PDF size must be between 1 byte and 64 MiB")
    _validate_document_name(document_name)
    printers = list_printers(run_command)
    printer = _find_printer(printers, printer_id)
    if not printer["accepting_jobs"]:
        raise PrinterBridgeError("printer is not accepting jobs")

    command = [
        "/usr/bin/lp",
        "-d",
        printer["name"],
        "-t",
        document_name,
        "-o",
        f"document-format={PDF_FORMAT}",
    ]
    result = run_command(command, pdf)
    _check_command(result, ["lp"])
    return result.stdout.decode("utf-8", errors="replace").strip()


def main(argv=None):
    """Run the list or local PDF submission sample."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--list", action="store_true", help="emit the current printer list")
    parser.add_argument("--print", dest="print_job", action="store_true", help="submit a local PDF through CUPS")
    parser.add_argument("--printer-id")
    parser.add_argument("--file", type=Path)
    parser.add_argument("--title", default="Sunshine print job")
    args = parser.parse_args(argv)

    try:
        if args.list == args.print_job:
            parser.error("choose exactly one of --list or --print")
        if args.list:
            print(json.dumps(list_printers(), ensure_ascii=False, sort_keys=True))
        else:
            if not args.printer_id or not args.file:
                parser.error("--print requires --printer-id and --file")
            result = submit_pdf(args.printer_id, args.file.read_bytes(), args.title)
            print(result)
    except (OSError, PrinterBridgeError) as error:
        print(f"printer bridge: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
