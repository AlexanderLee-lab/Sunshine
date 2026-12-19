#!/usr/bin/python3
"""Start signed Sunshine on the current main display, or optionally on the virtual display."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import selectors
import shlex
import socket
import subprocess
import sys
import time

BASE = Path.home() / 'Library/Application Support/RemoteDisplay'
HELPER = BASE / 'bin/remote-display'
SHELL_EXECUTABLE = BASE / 'SunshineShell.app/Contents/MacOS/SunshineShell'
SUNSHINE = '/Applications/Sunshine.app/Contents/MacOS/Sunshine'
STATUS_HELPER = Path(SUNSHINE).parent / 'sunshine-status'
CONFIG = Path.home() / '.config/sunshine/sunshine.conf'
STATE = CONFIG.parent / 'sunshine_state.json'
LOCK = BASE / 'sunshine.launch.lock'
DEFAULT_BASE_PORT = 47989


def _base_port():
    """Read Sunshine's configured base port, falling back to its default."""
    try:
        lines = CONFIG.read_text(encoding="utf-8").splitlines()
    except FileNotFoundError:
        return DEFAULT_BASE_PORT
    for line in lines:
        key, separator, value = line.partition("#")[0].partition("=")
        if not separator or key.strip() != "port":
            continue
        value = value.strip()
        if not value:
            continue
        if value.isascii() and value.isdecimal() and len(value) <= 5:
            port = int(value)
            if 1029 <= port <= 65514:
                return port
        break
    return DEFAULT_BASE_PORT


def _shell_tray_overrides():
    """Suppress the second menu bar icon when the control shell is installed."""
    if SHELL_EXECUTABLE.is_file() and os.access(SHELL_EXECUTABLE, os.X_OK):
        return ["system_tray=disabled"]
    return []


def _process_command(pid):
    """Return the complete command line for a process, or an empty string."""
    try:
        result = subprocess.run(
            ['/bin/ps', '-p', str(pid), '-o', 'command='],
            check=False,
            capture_output=True,
            text=True,
            timeout=3.0,
        )
    except subprocess.TimeoutExpired:
        return ''
    return result.stdout.strip()


def _listening_processes(port):
    """Return process IDs listening on a TCP port."""
    try:
        result = subprocess.run(
            ['/usr/sbin/lsof', '-b', '-w', '-nP', '-a', '-t', f'-iTCP:{port}', '-sTCP:LISTEN'],
            check=False,
            capture_output=True,
            text=True,
            timeout=3.0,
        )
    except subprocess.TimeoutExpired:
        return []
    pids = set()
    for line in result.stdout.splitlines():
        try:
            pids.add(int(line.strip()))
        except ValueError:
            continue
    return sorted(pids)


def _port_accepts_tcp(port, timeout=0.25):
    """Fallback TCP reachability probe when lsof is unavailable or times out."""
    try:
        with socket.create_connection(('127.0.0.1', port), timeout=timeout):
            return True
    except OSError:
        return False


def _command_executable(command):
    """Return the executable path from a process command line."""
    try:
        return shlex.split(command)[0]
    except (IndexError, ValueError):
        return ''


def _port_owners():
    """Return unique listeners on Sunshine's control and streaming ports."""
    owners = {}
    base_port = _base_port()
    for port in (base_port + 21, base_port, base_port + 1, base_port - 5):
        for pid in _listening_processes(port):
            owners[pid] = {
                'pid': pid,
                'port': port,
                'command': _process_command(pid),
            }
    return list(owners.values())


def _sunshine_port_owner():
    """Return a Sunshine listener, or raise for an unrelated port owner."""
    owners = _port_owners()
    if not owners:
        return None
    sunshine = [owner for owner in owners if _command_executable(owner['command']) == SUNSHINE]
    unrelated = [owner for owner in owners if owner not in sunshine]
    if unrelated:
        details = ', '.join(f"{item['command']} on {item['port']}" for item in unrelated)
        raise RuntimeError(f'Sunshine port is already occupied: {details}')
    return sunshine[0]


def _acquire_launch_lock():
    """Acquire a descriptor that survives exec into Sunshine."""
    BASE.mkdir(mode=0o700, parents=True, exist_ok=True)
    descriptor = os.open(LOCK, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    os.fchmod(descriptor, 0o600)
    try:
        fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        os.close(descriptor)
        return None
    flags = fcntl.fcntl(descriptor, fcntl.F_GETFD)
    fcntl.fcntl(descriptor, fcntl.F_SETFD, flags & ~fcntl.FD_CLOEXEC)
    return descriptor


def _status():
    """Print a small machine-readable snapshot for the future control shell."""
    owner = _sunshine_port_owner()
    web_port = _base_port() + 1
    running = owner is not None or _port_accepts_tcp(web_port)
    payload = {
        'running': running,
        'pid': owner['pid'] if owner else None,
        'port': owner['port'] if owner else (web_port if running else None),
        'command': owner['command'] if owner else None,
    }
    if STATUS_HELPER.is_file():
        try:
            result = subprocess.run(
                [str(STATUS_HELPER)],
                check=False,
                capture_output=True,
                text=True,
                timeout=3.0,
            )
            if result.returncode == 0:
                try:
                    payload.update(json.loads(result.stdout))
                except json.JSONDecodeError:
                    pass
        except subprocess.TimeoutExpired:
            pass
    print(json.dumps(payload, sort_keys=True))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--display", choices=("main", "virtual"), default="main")
    parser.add_argument("--status", action="store_true", help="print the current Sunshine process state")
    parser.add_argument("--web-ui-port", action="store_true", help="print the configured Web UI port")
    args = parser.parse_args()
    display = args.display
    field = "main" if display == "main" else "target"
    os.umask(0o077)
    # Local builds can point OpenSSL at the protected development directory.
    # Use the packaged library's matching configuration copied at installation.
    openssl_config = BASE / 'openssl.cnf'
    if openssl_config.is_file():
        os.environ.setdefault('OPENSSL_CONF', str(openssl_config))
    if args.status:
        _status()
        return
    if args.web_ui_port:
        print(_base_port() + 1)
        return

    os.environ.setdefault("SUNSHINE_HEADLESS_ADAPTIVE", "1")
    # The virtual screen is raised only when a stream starts without any screen.
    os.environ.setdefault("SUNSHINE_ON_DEMAND_DISPLAY", "1")
    lock_descriptor = _acquire_launch_lock()
    if lock_descriptor is None:
        print('Sunshine launch already owned by another startup process', flush=True)
        return
    owner = _sunshine_port_owner()
    if owner is not None:
        print(f"Sunshine already running as pid={owner['pid']}, leaving it in place", flush=True)
        return

    credentials = json.loads(STATE.read_text())
    if not credentials.get('username') or not credentials.get('password'):
        raise RuntimeError('Sunshine account setup is incomplete')
    if display == "main":
        # No fixed display number: each stream captures whatever screen is main
        # at that moment (the physical screen, or the on-demand virtual screen
        # Sunshine raises when the Mac is headless). A headless boot therefore
        # starts Sunshine without waiting for a screen.
        print("Starting Sunshine on the current main display", flush=True)
        os.execv(SUNSHINE, [SUNSHINE, str(CONFIG),
                            "dd_configuration_option=disabled", "dd_resolution_option=disabled",
                            "dd_refresh_rate_option=disabled", *_shell_tray_overrides()])
        return

    for _ in range(60):
        displays = json.loads(subprocess.check_output([str(HELPER), '--list']))
        target = next((item for item in displays if item.get(field)), None)
        if target:
            break
        time.sleep(0.5)
    else:
        raise RuntimeError(f'{display} display did not become available')

    # libdisplaydevice may derive a different device_id after a display rebuild.
    # Ask the same signed Sunshine binary for its current enumeration. The probe
    # uses loopback only, has no tray, and is stopped before the real instance.
    probe = subprocess.Popen(
        [SUNSHINE, str(CONFIG), 'bind_address=127.0.0.1',
         'system_tray=disabled', 'output_name=' + str(target['id'])],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
    selector = selectors.DefaultSelector()
    selector.register(probe.stdout, selectors.EVENT_READ)
    buffer = b''
    found = None
    deadline = time.monotonic() + 20
    marker = 'Currently available display devices:'
    try:
        while time.monotonic() < deadline:
            for key, _ in selector.select(0.5):
                block = os.read(key.fileobj.fileno(), 65536)
                if not block:
                    raise RuntimeError('Sunshine display-enumeration probe exited early; ' + buffer.decode('utf-8', errors='replace')[-2400:])
                buffer = (buffer + block)[-262144:]
                text = buffer.decode('utf-8', errors='replace')
                if marker not in text:
                    continue
                tail = text.split(marker, 1)[1].lstrip()
                try:
                    devices, _ = json.JSONDecoder().raw_decode(tail)
                except json.JSONDecodeError:
                    continue
                found = next((device['device_id'] for device in devices
                              if device.get('display_name') == str(target['id'])), None)
                if not found:
                    raise RuntimeError(f'Sunshine could not identify the {display} display')
                break
            if found:
                break
        if not found:
            raise RuntimeError('Timed out enumerating Sunshine displays')
    finally:
        selector.close()
        probe.terminate()
        try:
            probe.wait(timeout=8)
        except subprocess.TimeoutExpired:
            probe.kill()
            probe.wait()
        probe.stdout.close()

    print(f"Starting Sunshine on {display} display, display_id={target['id']}", flush=True)
    os.execv(SUNSHINE, [SUNSHINE, str(CONFIG), 'output_name=' + found, *_shell_tray_overrides()])


if __name__ == '__main__':
    try:
        main()
    except Exception as error:
        print('Sunshine startup: ' + str(error), file=sys.stderr, flush=True)
        sys.exit(1)
