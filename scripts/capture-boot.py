#!/usr/bin/env python3
"""Collect logs from one Android boot over ADB."""

import argparse
from dataclasses import dataclass
from datetime import datetime
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import time
from uuid import UUID


BOOT_ID = "/proc/sys/kernel/random/boot_id"
STATUS = (
    f"cat {BOOT_ID} && getprop sys.boot_completed && getprop init.svc.bootanim"
    " && uname -r && cat /proc/uptime"
)
OUTPUT_DIR = Path(__file__).resolve().parents[1] / "logs" / "brt"
REBOOT_TIMEOUT = 120
CONNECT_TIMEOUT = 900
CAPTURE_TIMEOUT = 420
AFTER_BOOT = 5


@dataclass(frozen=True)
class BootState:
    boot_id: str
    complete: bool
    animation: str
    kernel: str
    uptime: str


def adb(*args):
    try:
        result = subprocess.run(
            ["adb", *args], stdin=subprocess.DEVNULL, capture_output=True, timeout=5
        )
    except subprocess.TimeoutExpired:
        return None
    if b"more than one device/emulator" in result.stderr:
        raise RuntimeError("Select the target device with ANDROID_SERIAL.")
    return result if result.returncode == 0 else None


def online():
    result = adb("devices")
    if result is None:
        return None
    serial = os.environ.get("ANDROID_SERIAL")
    connected = []
    for line in result.stdout.decode(errors="replace").splitlines():
        name, _, state = line.partition("\t")
        if state.strip() == "device" and (not serial or name == serial):
            connected.append(name)
    if len(connected) > 1:
        raise RuntimeError("Select the target device with ANDROID_SERIAL.")
    return bool(connected)


def boot_state():
    result = adb("shell", "-T", STATUS)
    if result is None:
        return None
    fields = result.stdout.decode(errors="replace").splitlines()
    if len(fields) != 5:
        return None
    boot_id, complete, animation, kernel, uptime = fields
    try:
        boot_id = str(UUID(boot_id.strip()))
    except ValueError:
        return None
    return BootState(boot_id, complete == "1", animation, kernel, uptime)


def wait_for_boot(wait_for_reboot):
    connected = online()
    if connected is None:
        raise RuntimeError("Could not query the ADB device list.")
    initial = boot_state() if connected else None
    if initial and not wait_for_reboot:
        return initial
    if connected and wait_for_reboot and initial is None:
        raise RuntimeError("ADB is online but the current boot_id could not be read.")

    previous = initial.boot_id if initial else None
    disconnected = previous is None
    deadline = time.monotonic() + (CONNECT_TIMEOUT if disconnected else REBOOT_TIMEOUT)
    message = f"Waiting for a new boot (current boot_id={previous})" if previous else "Waiting for ADB"
    print(message, flush=True)
    while time.monotonic() < deadline:
        state = boot_state()
        if state and state.boot_id != previous:
            return state
        if state is None and not disconnected and online() is False:
            disconnected = True
            deadline = time.monotonic() + CONNECT_TIMEOUT
        time.sleep(0.2)
    if previous:
        raise RuntimeError(f"Timed out waiting for a new boot (boot_id={previous}).")
    raise RuntimeError("Timed out waiting for ADB and a readable boot_id.")


def on_boot(boot_id, command):
    return f'test "$(cat {BOOT_ID})" = {boot_id} && {command}'


def note(directory, message):
    timestamp = datetime.now().astimezone().isoformat(timespec="milliseconds")
    with (directory / "notes.log").open("a", encoding="utf-8") as log:
        log.write(f"[{timestamp}] {message}\n")


class Stream:
    def __init__(self, directory, name, command):
        self.directory = directory
        self.name = name
        self.command = command
        self.part = 0
        self.process = None

    def start(self):
        if self.process is not None and self.process.poll() is None:
            return False
        self.part += 1
        path = self.directory / f"{self.name}-{self.part:03}.log"
        with path.open("wb") as log, (self.directory / f"{self.name}.stderr.log").open("ab") as errors:
            self.process = subprocess.Popen(
                ["adb", "shell", "-T", self.command],
                stdin=subprocess.DEVNULL, stdout=log, stderr=errors,
            )
        note(self.directory, f"Started {path.name}")
        return True

    def stop(self):
        if self.process is None or self.process.poll() is not None:
            return
        self.process.terminate()
        try:
            self.process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()


def save_dmesg(directory, boot_id, name):
    result = adb("shell", "-T", on_boot(boot_id, "su -c dmesg"))
    if result is None or not result.stdout:
        return False
    (directory / name).write_bytes(result.stdout)
    return True


def save_pstore(directory, boot_id):
    note(directory, f"Reading pstore from boot_id={boot_id}")
    listing = on_boot(boot_id, "su -c 'find /sys/fs/pstore -maxdepth 1 -type f -print'")
    for delay in (0, 1, 2):
        if delay:
            time.sleep(delay)
        result = adb("shell", "-T", listing)
        if result is not None:
            break
    if result is None:
        note(directory, "Could not list /sys/fs/pstore (check ADB and su).")
        return
    if not result.stdout.strip():
        note(directory, "No pstore records found.")
        return
    target = directory / "pstore"
    target.mkdir()
    for entry in result.stdout.decode(errors="replace").splitlines():
        match = re.fullmatch(r"/sys/fs/pstore/([A-Za-z0-9][A-Za-z0-9._-]*)", entry)
        if not match:
            note(directory, f"Skipped unexpected pstore path {entry!r}")
            continue
        name = match[1]
        command = "su -c " + shlex.quote("cat " + entry)
        record = adb("shell", "-T", on_boot(boot_id, command))
        if record is None:
            note(directory, f"Could not read {entry}")
            continue
        (target / name).write_bytes(record.stdout)
        note(directory, f"Saved pstore/{name}")


def capture(directory, first):
    boot_id = first.boot_id
    logcat = Stream(directory, "logcat", on_boot(boot_id, "exec logcat -b all"))
    kmsg = Stream(directory, "kmsg", on_boot(boot_id, "exec su -c 'cat /dev/kmsg'"))
    early_dmesg = False
    state = first
    complete_at = None
    complete = False
    pstore_boot = boot_id
    reason = "Timed out waiting for sys.boot_completed=1."
    deadline = time.monotonic() + CAPTURE_TIMEOUT
    note(directory, f"Capturing boot_id={boot_id}")
    try:
        while (state is None or state.boot_id == boot_id) and time.monotonic() < deadline:
            if state is None:
                logcat.stop()
                kmsg.stop()
                complete_at = None
            else:
                if logcat.start() or not state.complete:
                    complete_at = None
                if not early_dmesg:
                    early_dmesg = save_dmesg(directory, boot_id, "dmesg-early.txt")
                if early_dmesg:
                    kmsg.start()
                note(directory, f"uptime={state.uptime} complete={int(state.complete)} "
                                f"bootanim={state.animation} kernel={state.kernel}")
                if state.complete:
                    now = time.monotonic()
                    if complete_at is None:
                        complete_at = now
                    if now - complete_at >= AFTER_BOOT:
                        reason = "Boot complete."
                        complete = True
                        break
            time.sleep(1)
            state = boot_state()
        if state and state.boot_id != boot_id:
            pstore_boot = state.boot_id
            reason = f"Device rebooted during capture (new boot_id={pstore_boot})."
        elif not save_dmesg(directory, boot_id, "dmesg-final.txt"):
            note(directory, "Could not collect final dmesg (check ADB and su).")
    finally:
        logcat.stop()
        kmsg.stop()

    if complete and not any(path.stat().st_size for path in directory.glob("logcat-[0-9]*.log")):
        reason = "Boot completed but no logcat output was captured."
        complete = False
    note(directory, reason)
    print(reason, flush=True)
    save_pstore(directory, pstore_boot)
    return 0 if complete else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wait-for-reboot", action="store_true",
                        help="require a new boot_id when ADB is already online")
    parser.add_argument("--output-dir", type=Path, default=OUTPUT_DIR,
                        help="parent directory for captures (default: logs/brt in the checkout)")
    args = parser.parse_args()
    try:
        first = wait_for_boot(args.wait_for_reboot)
        args.output_dir.mkdir(parents=True, exist_ok=True)
        prefix = datetime.now().strftime("%Y%m%d-%H%M%S") + f"-{first.boot_id[:8]}-"
        directory = Path(tempfile.mkdtemp(prefix=prefix, dir=args.output_dir))
        print(f"Capturing to {directory}", flush=True)
        return capture(directory, first)
    except KeyboardInterrupt:
        print("Capture interrupted.")
        return 130
    except (OSError, RuntimeError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
