"""Edit the settings below, then run this file with Python and pyserial.

No arguments or prompts. Close any other program using the port and start with
STA disconnected and SoftAP off. Uses Quectel QSTAAPINFO/QSOFTAP AT commands.
Exit codes: 0 passed, 1 failed, 130 interrupted. A forced kill cannot clean up.
"""

import re
import time

# Editable settings. Keep real credentials out of source control.
PORT = "COM12"
BAUD_RATE = 115200
STA_SSID = "YOUR_STA_SSID"
STA_PASSWORD = "YOUR_STA_PASSWORD"
AP_SSID = "YOUR_AP_SSID"
AP_PASSWORD = "YOUR_AP_PASSWORD"
LOOPS = 10
BETWEEN_CYCLES_SECONDS = 1.0

STA_CONNECT_TIMEOUT = 25.0
STA_STOP_TIMEOUT = 45.0
AP_START_TIMEOUT = 25.0
AP_STOP_TIMEOUT = 45.0
CLEANUP_TIMEOUT = 10.0  # Per stop command; cleanup is best effort.

GOT_IP = b'+QSTASTAT: "GOT_IP"'
STA_DISCONNECTED = b'+QSTASTAT: "WLAN_DISCONNECTED"'
AP_UP = b'+QAPSTAT: "AP_UP"'
AP_DOWN = b'+QAPSTAT: "AP_DOWN"'
STA_STOP = "AT+QSTASTOP"
AP_STOP = "AT+QSOFTAPSTOP"


class AtError(Exception):
    """A failure safe to report without logging serial data or command arguments."""


def log(message):
    print(message, flush=True)


def wifi_command(name, ssid, password):
    # The documented syntax has quoted fields, but no documented escape rules.
    for value in (ssid, password):
        if any(not char.isprintable() or char in '"\\' for char in value):
            raise AtError(f"{name}: credentials cannot contain controls, quotes or backslashes")
    if not ssid:
        raise AtError(f"{name}: SSID cannot be empty")
    return f'{name}="{ssid}","{password}"'


def expect(port, step, command, timeout, event=None, reject=()):
    """Send one command, then match complete lines in either order."""
    expected = {b"OK"}
    if event is not None:
        expected.add(event)
    try:
        port.reset_input_buffer()  # Don't match replies buffered before this command.
        payload = (command + "\r\n").encode("utf-8")
        if port.write(payload) != len(payload):
            raise AtError(f"{step}: incomplete serial write")
        deadline = time.monotonic() + timeout
        partial = b""
        while time.monotonic() < deadline:
            chunk = port.read(max(1, min(port.in_waiting, 4096)))
            if not chunk:
                continue
            lines = (partial + chunk).splitlines(keepends=True)
            partial = b""
            if not lines[-1].endswith((b"\r", b"\n")):
                partial = lines.pop()
            for line in lines:
                # Allow different spacing after the colon; never print raw lines
                # (the firmware may echo commands containing credentials).
                line = re.sub(rb"^([+]Q(?:STA|AP)STAT):\s*", rb"\1: ", line.strip())
                if line in (b"ERROR", b"FAIL") or line.startswith((b"+CME ERROR:", b"+CMS ERROR:")):
                    raise AtError(f"{step}: firmware returned an AT error")
                if line in reject:
                    raise AtError(f"{step}: unexpected {line.decode('ascii')}")
                expected.discard(line)
            if not expected:
                return
    except OSError:
        raise AtError(f"{step}: serial I/O failed") from None
    missing = ", ".join(item.decode("ascii") for item in sorted(expected))
    raise AtError(f"{step}: timed out after {timeout:g}s waiting for {missing}")


def cleanup(port):
    log("Best-effort cleanup: stopping STA and SoftAP")
    # An already stopped interface need not send a URC, and can return ERROR.
    for step, command in (("cleanup STA stop", STA_STOP), ("cleanup SoftAP stop", AP_STOP)):
        try:
            expect(port, step, command, CLEANUP_TIMEOUT)
        except AtError as error:
            log(f"Cleanup warning: {error}")


def run_cycles(port, sta_command, ap_command, loops):
    steps = (
        ("Connect STA", sta_command, STA_CONNECT_TIMEOUT, GOT_IP, (STA_DISCONNECTED,)),
        ("Disconnect STA", STA_STOP, STA_STOP_TIMEOUT, STA_DISCONNECTED, ()),
        ("Start SoftAP", ap_command, AP_START_TIMEOUT, AP_UP, ()),
        ("Reconnect STA with SoftAP on", sta_command, STA_CONNECT_TIMEOUT, GOT_IP,
         (STA_DISCONNECTED, AP_DOWN)),
        ("Disconnect STA with SoftAP on", STA_STOP, STA_STOP_TIMEOUT, STA_DISCONNECTED, (AP_DOWN,)),
        ("Stop SoftAP", AP_STOP, AP_STOP_TIMEOUT, AP_DOWN, ()),
    )
    completed = 0
    try:
        for cycle in range(1, loops + 1):
            for step, command, timeout, event, reject in steps:
                label = f"Cycle {cycle}/{loops}: {step}"
                log(label)
                expect(port, label, command, timeout, event, reject)
            completed += 1
            log(f"Cycle {cycle}/{loops}: PASS")
            if cycle < loops:
                time.sleep(BETWEEN_CYCLES_SECONDS)
    finally:
        # A successful last step already confirmed both interfaces were stopped.
        if completed < loops:
            cleanup(port)


def main():
    try:
        if LOOPS < 1:
            raise AtError("LOOPS must be positive")
        if (STA_SSID == "YOUR_STA_SSID" or STA_PASSWORD == "YOUR_STA_PASSWORD"
                or AP_SSID == "YOUR_AP_SSID" or AP_PASSWORD == "YOUR_AP_PASSWORD"):
            raise AtError("Edit STA_SSID, STA_PASSWORD, AP_SSID and AP_PASSWORD before running")
        sta_command = wifi_command("AT+QSTAAPINFO", STA_SSID, STA_PASSWORD)
        ap_command = wifi_command("AT+QSOFTAP", AP_SSID, AP_PASSWORD)
        try:
            import serial
        except ImportError:
            raise AtError("pyserial is required (python -m pip install pyserial)") from None
        log(f"Wi-Fi STA/SoftAP regression on {PORT} at {BAUD_RATE} baud ({LOOPS} cycles)")
        with serial.Serial(PORT, BAUD_RATE, timeout=0.1, write_timeout=2.0) as port:
            run_cycles(port, sta_command, ap_command, LOOPS)
    except AtError as error:
        log(f"FAIL: {error}")
        return 1
    except OSError:
        log("FAIL: could not open or close the serial port; check the port and whether it is in use")
        return 1
    except KeyboardInterrupt:
        log("Interrupted")
        return 130
    log(f"PASS: {LOOPS}/{LOOPS} cycles completed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
