#!/usr/bin/env python3
"""Interactive wizard for the whole own-cloud flow: BLE name -> TEA key -> PKI -> broker -> provision -> OTA.

Walks the steps of ../README.md in order and calls the very same scripts in this folder, so nothing
happens here that you could not do by hand -- it just stops you from re-typing the BLE name, the key and
your LAN IP five times when you are converting more than one bridge.

Contributed by @nboehlke (issue #141), adapted for this repository: it no longer clones the repo or
deletes it afterwards (you are running it from inside the checkout), the OTA watch follows the log lines
mqtts_server.py actually writes, and nothing touches your firewall or your files without being asked.

Linux and macOS drive the TEA-key step through a pty so its hidden password prompt behaves; on Windows
that step runs in the foreground instead and you paste the key back. Everything else is the same.

    python provision_wizard.py
"""

from __future__ import annotations

import argparse
import getpass
import os
import re
import socket
import subprocess
import sys
import time
from pathlib import Path
from typing import Optional

TOOLS = Path(__file__).resolve().parent
NEEDED = ["fetch_tea_key.py", "gen_certs.py", "mqtts_server.py", "ble_provision.py"]
DEFAULT_PORT = 8883
HEX32 = re.compile(r"\b([0-9a-fA-F]{32})\b")
# The lines mqtts_server.py really logs (see its log() calls) -- "  -> OTA chunk offset=512 len=512
# (37% of 1367344)" and, on the final chunk, "[LAST -- will not re-offer]".
OTA_PCT = re.compile(r"\((\d+)% of (\d+)\)")
OTA_LAST = "[LAST"
OTA_ACK = "device ACKed the OTA offer"


# ----------------------------------------------------------------- small talk
def step(n: int, title: str) -> None:
    print("\n=== %d. %s ===" % (n, title))


def say(msg: str) -> None:
    print("    " + msg)


def prompt(text: str) -> str:
    """input(), but a closed stdin ends the wizard with a sentence instead of an EOFError traceback.

    isatty() is not enough to catch that up front: on Windows a redirected NUL reports itself as a
    terminal, so the only reliable signal is the read failing."""
    try:
        return input(text)
    except EOFError:
        die("no input available -- this wizard is interactive, run it in a terminal.")


def ask(prompt_text: str, default: str = "") -> str:
    raw = prompt("%s%s: " % (prompt_text, (" [%s]" % default) if default else "")).strip()
    return raw or default


def ask_yes_no(prompt_text: str, default: bool) -> bool:
    while True:
        raw = prompt("%s [%s]: " % (prompt_text, "Y/n" if default else "y/N")).strip().lower()
        if not raw:
            return default
        if raw in ("y", "yes", "j", "ja"):
            return True
        if raw in ("n", "no", "nein"):
            return False
        print("Please answer y or n.")


def die(msg: str) -> "NoReturn":  # noqa: F821
    print("\n[x] " + msg)
    sys.exit(1)


def run(cmd: list, check: bool = True) -> int:
    print("$ " + " ".join(str(c) for c in cmd))
    return subprocess.run([str(c) for c in cmd], cwd=str(TOOLS), check=check).returncode


# ----------------------------------------------------------------- environment
def check_env() -> None:
    missing = [n for n in NEEDED if not (TOOLS / n).exists()]
    if missing:
        die("run this from the tools folder of the repository -- missing: " + ", ".join(missing))
    if not sys.stdin.isatty():
        die("this wizard is interactive; run it in a terminal (the individual scripts take arguments).")
    gaps = []
    for mod, pkg in (("bleak", "bleak"), ("cryptography", "cryptography"), ("paho.mqtt", "paho-mqtt")):
        try:
            __import__(mod)
        except ImportError:
            gaps.append(pkg)
    if gaps:
        die("missing Python packages: %s\n    %s -m pip install %s"
            % (", ".join(gaps), sys.executable, " ".join(gaps)))


def local_ipv4() -> str:
    """The address of the interface that would reach the LAN -- what the bridge has to connect back to."""
    try:   # no traffic is sent on a UDP connect(); it only picks the route
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect(("1.1.1.1", 53))
            return s.getsockname()[0]
        finally:
            s.close()
    except OSError:
        return ""


# ----------------------------------------------------------------- the steps
def pick_ble_name() -> str:
    step(2, "Which bridge? (BLE name)")
    say("Plug the bridge in, or hold its button for ~2 s, so it advertises.")
    prompt("    press Enter when it is powered ")
    import asyncio

    from bleak import BleakScanner

    while True:
        print("    scanning 8 s for OBI-* ...")
        try:
            devs = asyncio.run(BleakScanner.discover(timeout=8.0))
        except Exception as e:                     # no adapter, no permission, BlueZ not running, ...
            say("BLE scan failed (%s)" % e)
            devs = []
        found = sorted({(d.name, d.address) for d in devs if d.name and d.name.upper().startswith("OBI-")})
        for i, (name, addr) in enumerate(found, 1):
            print("      [%d] %s  (%s)" % (i, name, addr))
        if not found:
            say("nothing found. The stock bridge only advertises in setup mode -- button ~2 s.")
        choice = ask("select a number, type a name (OBI-XXXXXX), or 'r' to rescan",
                     "1" if len(found) == 1 else "")
        if choice.lower() == "r":
            continue
        if choice.isdigit() and 1 <= int(choice) <= len(found):
            return found[int(choice) - 1][0].upper()
        if choice.upper().startswith("OBI-"):
            return choice.upper()


def fetch_key_via_pty(ble_name: str) -> Optional[str]:
    """Run fetch_tea_key.py on a pty so getpass() still hides the password, and answer what we know.

    Returns the key, or None if the pty route is not available (Windows) or the run produced none.
    """
    try:
        import pty
        import select
        import termios
        import tty
    except ImportError:
        return None                                 # Windows: the caller falls back to a plain run

    import fcntl

    master, slave = pty.openpty()

    def own_the_pty() -> None:
        # The pty has to become the child's CONTROLLING terminal, not just its stdin: getpass() opens
        # /dev/tty rather than reading stdin, so without this it would reach past the pty to the real
        # terminal -- and then it and the relay below would be two readers fighting over every keystroke,
        # with half the password ending up in the next prompt. With the pty as /dev/tty the child turns
        # the echo off on it, the relay stays the only reader of the real terminal, and the password
        # still never appears on screen.
        os.setsid()
        fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

    proc = subprocess.Popen([sys.executable, "fetch_tea_key.py"], cwd=str(TOOLS),
                            stdin=slave, stdout=slave, stderr=slave, close_fds=True,
                            preexec_fn=own_the_pty)
    os.close(slave)
    fd = sys.stdin.fileno()
    saved = termios.tcgetattr(fd)
    seen, answered = [], False
    try:
        tty.setraw(fd)
        while True:
            ready, _, _ = select.select([master, fd], [], [], 0.2)
            if master in ready:
                try:
                    data = os.read(master, 4096)
                except OSError:
                    data = b""
                if not data:
                    break
                seen.append(data)
                sys.stdout.buffer.write(data)
                sys.stdout.buffer.flush()
                # it asks for the BLE name last, and we already know that one
                tail = b"".join(seen[-4:]).decode("utf-8", "ignore")
                if not answered and "BLE name" in tail:
                    os.write(master, (ble_name + "\n").encode())
                    answered = True
            if fd in ready:
                try:
                    typed = os.read(fd, 1024)
                except OSError:
                    typed = b""
                if typed:
                    os.write(master, typed)
            if proc.poll() is not None:
                while True:
                    try:
                        rest = os.read(master, 4096)
                    except OSError:
                        rest = b""
                    if not rest:
                        break
                    seen.append(rest)
                    sys.stdout.buffer.write(rest)
                    sys.stdout.buffer.flush()
                break
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, saved)
        os.close(master)
    proc.wait()
    # the script prints "TEA key for OBI-XXXXXX:\n  <32 hex>" last, so the last match is the key
    hits = HEX32.findall(b"".join(seen).decode("utf-8", "ignore"))
    return hits[-1].lower() if hits else None


def get_tea_key(ble_name: str) -> str:
    step(3, "TEA key for %s" % ble_name)
    say("Your heyOBI login is sent to the vendor cloud by fetch_tea_key.py, not stored here.")
    say("(No account? Read the key over UART instead -- cmd 49, see ../README.md.)")
    key = None
    if ask_yes_no("Fetch it from the cloud now?", True):
        key = fetch_key_via_pty(ble_name)
        if key is None and os.name == "nt":
            run([sys.executable, "fetch_tea_key.py"], check=False)   # inherits the console; prompts work
    if key:
        say("key: %s" % key)
        return key
    while True:
        manual = ask("TEA key (32 hex characters)").lower()
        if re.fullmatch(r"[0-9a-f]{32}", manual):
            return manual
        print("    that is not 32 hex characters.")


def ensure_pki() -> Path:
    step(4, "Your own PKI")
    cfg = TOOLS / "pki" / "ble_config.json"
    if cfg.exists() and not ask_yes_no("pki/ble_config.json exists. Generate a fresh PKI?", False):
        say("keeping the existing certificates")
        return cfg
    guess = local_ipv4()
    host = ask("LAN IP of THIS machine (the bridge connects back to it)", guess)
    if not re.fullmatch(r"\d+\.\d+\.\d+\.\d+", host):
        die("not an IPv4 address: %r" % host)
    run([sys.executable, "gen_certs.py", "--host", host])
    if not cfg.exists():
        die("gen_certs.py did not produce %s" % cfg)
    return cfg


def pick_firmware() -> Optional[Path]:
    step(5, "Firmware to flash (optional)")
    say("Leave empty to only move the bridge to your broker and flash later.")
    shipped = sorted(TOOLS.glob("Precompiled_Open_Obi_Energy_Tracker_replacement_firmware_*.bin"))
    default = str(shipped[-1].name) if shipped else ""
    if default:
        say("found in this folder: %s (this project's firmware, deliberately an old build -- it updates"
            " itself from its web interface afterwards)" % default)
    raw = ask("firmware .bin", default)
    if not raw:
        return None
    fw = (TOOLS / raw) if not Path(raw).is_absolute() else Path(raw)
    fw = fw.expanduser()
    if not fw.exists():
        die("no such file: %s" % fw)
    with fw.open("rb") as f:
        if f.read(1) != b"\xe9":
            die("%s does not start with 0xE9 -- that is not an ESP32 app image" % fw.name)
    return fw


def watch_ota(log: Path, started_at: int, minutes: float = 8.0) -> bool:
    """Follow the broker log until the last OTA chunk went out. True if it did."""
    print()
    say("Flashing. Do NOT power the bridge off until this reports the last chunk.")
    deadline = time.time() + minutes * 60
    pos, pct, acked, total = started_at, -1, False, 0
    while time.time() < deadline:
        if log.exists():
            with log.open("r", encoding="utf-8", errors="ignore") as f:
                f.seek(pos)
                chunk = f.read()
                pos = f.tell()
            for line in chunk.splitlines():
                if OTA_ACK in line and not acked:
                    acked = True
                    say("the bridge accepted the offer and is pulling the image")
                m = OTA_PCT.search(line)
                if m:
                    p, total = int(m.group(1)), int(m.group(2))
                    if p != pct:
                        pct = p
                        print("\r    %3d %% of %d bytes" % (pct, total), end="", flush=True)
                if OTA_LAST in line:
                    print("\r    100 %% of %d bytes -- last chunk sent" % total)
                    return True
        time.sleep(1.0)
    print()
    if pct < 0:
        say("no OTA chunk was requested within %g min." % minutes)
        say("The bridge has to reach %s:%d and finish provisioning first -- check the log." % ("this host", DEFAULT_PORT))
    else:
        say("stopped at %d %% -- see %s" % (pct, log.name))
    return False


# ----------------------------------------------------------------- main
def main() -> None:
    ap = argparse.ArgumentParser(description="Interactive own-cloud provisioning wizard.")
    ap.add_argument("--port", type=int, default=DEFAULT_PORT, help="MQTTS port to serve (default 8883)")
    args = ap.parse_args()

    print(__doc__.strip().splitlines()[0])
    check_env()
    step(1, "Where we are")
    say("tools: %s" % TOOLS)
    say("python: %s" % sys.executable)

    ble_name = pick_ble_name()
    key = get_tea_key(ble_name)
    cfg = ensure_pki()
    firmware = pick_firmware()

    step(6, "Wi-Fi the bridge should join")
    ssid = ""
    while not ssid:
        ssid = prompt("    SSID: ")
    wifi_pw = getpass.getpass("    password (hidden): ")
    if len(wifi_pw.encode("utf-8")) > 32:
        say("warning: stock firmware 1.0.1 only handles 32 bytes -- a longer one is silently rejected.")
    say("note: this is handed to ble_provision.py as an argument, so it is visible in the process list"
        " of this machine while it runs.")
    unbind = ask_yes_no("    Unbind from the previous owner first (--unbind)?", True)
    pair = ask_yes_no("    Pair a reader in the same session (BLE closes afterwards)?", True)
    if pair:
        say("have the reader powered and in range; you get a menu of the ones it finds.")

    if os.name == "posix" and Path("/usr/sbin/ufw").exists():
        if ask_yes_no("    Open TCP %d in ufw? (stays open until you remove it)" % args.port, False):
            run(["sudo", "ufw", "allow", "%d/tcp" % args.port], check=False)
            say("undo later with: sudo ufw delete allow %d/tcp" % args.port)

    step(7, "Broker, provisioning, flash")
    log = TOOLS / "mqtts_server.log"
    started_at = log.stat().st_size if log.exists() else 0
    cmd = [sys.executable, "mqtts_server.py", "--host", "0.0.0.0", "--port", str(args.port)]
    if firmware:
        cmd += ["--ota-firmware", str(firmware)]
    print("$ " + " ".join(cmd) + "   > %s" % log.name)
    with log.open("a", encoding="utf-8") as lf:
        server = subprocess.Popen([str(c) for c in cmd], cwd=str(TOOLS), stdout=lf,
                                  stderr=subprocess.STDOUT)
        time.sleep(1.5)
        if server.poll() is not None:
            die("mqtts_server.py exited at once (code %s). Tail of %s:\n%s"
                % (server.returncode, log.name, log.read_text(encoding="utf-8", errors="ignore")[-800:]))
        flashed = False
        try:
            prov = [sys.executable, "ble_provision.py", "--config", str(cfg), "--key", key,
                    "--ssid", ssid, "--password", wifi_pw]
            if unbind:
                prov.append("--unbind")
            prov.append("--pair-sensor" if pair else "--no-pair-sensor")
            # echo the call without the three secrets in it (key, SSID, Wi-Fi password): index 10 is where
            # the plain flags start, so slicing earlier would print the very password we just hid
            print("$ " + " ".join(str(c) for c in prov[:4]) + " --key *** --ssid *** --password *** "
                  + " ".join(prov[10:]))
            if subprocess.run([str(c) for c in prov], cwd=str(TOOLS), check=False).returncode != 0:
                say("ble_provision.py reported a problem -- the bridge may not have taken the config.")
            if firmware:
                flashed = watch_ota(log, started_at, minutes=8.0)
        finally:
            if server.poll() is None:
                server.terminate()
                try:
                    server.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    server.kill()
                say("broker stopped.")

    step(8, "What now")
    say("broker log : %s" % log)
    say("your PKI   : %s  (keep it -- the bridge trusts these certificates)" % (TOOLS / "pki"))
    if flashed:
        say("The bridge is rebooting into the new firmware. It will NOT come back to this broker and it")
        say("no longer advertises over BLE -- that is normal, see 'After the local firmware boots' in")
        say("../README.md: either it is already on your Wi-Fi (look up its IP in the router, often the")
        say("same one as before) or it opens the setup hotspot OpenOBI-XXXXXX at http://192.168.4.1/.")
    elif firmware:
        say("The flash did not complete. The bridge only switches slots at 100 %, so it is still running")
        say("its old firmware -- you can simply run this again.")
    else:
        say("The bridge is now on your broker. To flash later:")
        say("  %s mqtts_server.py --host 0.0.0.0 --port %d --ota-firmware fw.bin" % (sys.executable, args.port))
    say("Nothing was deleted; remove pki/ and %s yourself when you are done with them." % log.name)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\n[!] aborted.")
        sys.exit(130)
