#!/usr/bin/env python3
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time


def main():
    build = Path(os.environ.get("top_builddir", "../..")).resolve()
    source = Path(os.environ.get("srcdir", ".")).resolve()
    binary = build / "util/.libs/wmctrld"
    if not binary.exists() or "#define HAVE_WMCTRLD_LIBDDCUTIL 1" not in (
        build / "config.h"
    ).read_text():
        print("SKIP: wmctrld with libddcutil is not built")
        return 77

    with tempfile.TemporaryDirectory(prefix="wmctrld-service-") as tmp:
        root = Path(tmp)
        fake = root / "fake-ddc.so"
        subprocess.run(
            [os.environ.get("CC", "cc"), "-shared", "-fPIC",
             str(source / "fake_wmctrld_ddc.c"), "-o", str(fake)],
            check=True,
        )
        (root / "wmaker").mkdir(mode=0o700)
        (root / "backlight").mkdir()
        connector = root / "drm/card0-DP-1"
        connector.mkdir(parents=True)
        (connector / "status").write_text("connected\n")
        (connector / "edid").write_bytes(b"first display")
        connector2 = root / "drm/card0-DP-2"
        connector2.mkdir(parents=True)
        (connector2 / "status").write_text("connected\n")
        (connector2 / "edid").write_bytes(b"second display")
        ipc_path = root / "wmaker/ipc.test"
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.bind(str(ipc_path))
        server.listen()
        server.settimeout(0.1)
        stop = threading.Event()
        reject_next = threading.Event()
        messages = []

        def receive_exact(conn, count):
            data = b""
            while len(data) < count:
                part = conn.recv(count - len(data))
                if not part:
                    raise EOFError("short IPC frame")
                data += part
            return data

        def osd_server():
            while not stop.is_set():
                try:
                    conn, _ = server.accept()
                except socket.timeout:
                    continue
                with conn:
                    magic, length, kind = struct.unpack("=8sII", receive_exact(conn, 16))
                    assert magic == b"wmaker0\n" and kind == 0
                    messages.append(receive_exact(conn, length).decode())
                    reply = b"{success=NO;}" if reject_next.is_set() else b"{}"
                    reject_next.clear()
                    conn.sendall(struct.pack("=8sII", b"wmaker0\n", len(reply), 0) + reply)

        thread = threading.Thread(target=osd_server)
        thread.start()
        preload = str(fake)
        if b"__asan_init" in binary.read_bytes():
            libasan = subprocess.run(
                [os.environ.get("CC", "cc"), "-print-file-name=libasan.so"],
                capture_output=True, text=True, check=False,
            ).stdout.strip()
            if libasan and Path(libasan).exists():
                preload = f"{libasan} {fake}"
        env = os.environ.copy()
        env.update({
            "DISPLAY": ":196",
            "XDG_RUNTIME_DIR": str(root),
            "WMAKER_IPC_SOCKET": str(ipc_path),
            "WMCTRLD_SYSFS_ROOT": str(root / "backlight"),
            "WMCTRLD_DRM_ROOT": str(root / "drm"),
            "FAKE_DDC_LOG": str(root / "ddc.log"),
            "FAKE_DDC_FAIL": str(root / "ddc-fail"),
            "DBUS_SESSION_BUS_ADDRESS": f"unix:path={root / 'no-session-bus'}",
            "LD_PRELOAD": preload,
            "LD_LIBRARY_PATH": f"{build / 'WINGs/.libs'}:{build / 'wrlib/.libs'}",
        })
        for key in ("WMCTRLD_BACKLIGHT_DEVICE", "WMCTRLD_DDCUTIL", "WMCTRLD_DDC_DISPLAY"):
            env.pop(key, None)

        log = root / "ddc.log"
        service_log = root / "service.log"
        pidfile = root / "service.pid"
        service = None

        def events():
            return [line.split() for line in log.read_text().splitlines()] if log.exists() else []

        def command(*args, environment=env):
            result = subprocess.run([str(binary), *args], env=environment,
                                    capture_output=True, text=True, timeout=15)
            assert result.returncode == 0, (args, result.stderr)

        def stop_service():
            if service is None or service.poll() is not None:
                return
            pid = int(pidfile.read_text())
            listed = subprocess.run(
                ["pgrep", "-a", "-u", str(os.getuid()), "-x", "wmctrld"],
                capture_output=True, text=True, check=False,
            ).stdout.splitlines()
            assert pid == service.pid and any(line.startswith(f"{pid} ") for line in listed)
            assert b"DISPLAY=:196\0" in Path(f"/proc/{pid}/environ").read_bytes()
            os.kill(pid, 15)
            assert service.wait(timeout=10) == 0

        try:
            with service_log.open("w") as output:
                service = subprocess.Popen([str(binary)], env=env, stdout=output, stderr=output)
            pidfile.write_text(str(service.pid))
            deadline = time.monotonic() + 10
            while not any(e[0] == "ready" for e in events()):
                assert service.poll() is None, service_log.read_text()
                assert time.monotonic() < deadline, service_log.read_text()
                time.sleep(0.02)

            second = subprocess.run([str(binary)], env=env, capture_output=True, timeout=5)
            assert second.returncode != 0

            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
                client.connect(str(ipc_path) + ".ctrld")
                bad_request = b"(brightness)"
                client.sendall(struct.pack("=8sII", b"wmaker0\n", len(bad_request), 0) + bad_request)
                magic, length, kind = struct.unpack("=8sII", receive_exact(client, 16))
                assert (magic, length, kind) == (b"wmaker0\n", 1, 0)
                assert receive_exact(client, 1) == b"1"

            started = time.monotonic()
            command("brightness", "up")
            command("contrast", "set", "70")
            command("brightness", "down")
            command("brightness", "up", "--step", "7")
            elapsed = time.monotonic() - started
            assert elapsed < 0.7, f"warm requests took {elapsed:.3f}s"
            initial = events()
            assert len([e for e in initial if e[0] == "init"]) == 1, initial
            sets = [(int(e[2]), int(e[3])) for e in initial if e[0] == "set"]
            assert sets == [(16, 55), (18, 70), (16, 50), (16, 57)], sets
            assert all(int(e[1]) == service.pid for e in initial), initial
            assert len(messages) == 4 and "Brightness" in messages[0] and "Contrast" in messages[1]
            def osd_items(message):
                return [token.strip('()",') for token in
                        message.replace("(", " ").replace(")", " ").split()]
            assert all(osd_items(message)[3] == "-" for message in messages[:4]), messages[:4]

            reject_next.set()
            failed = subprocess.run([str(binary), "brightness", "up"], env=env,
                                    capture_output=True, text=True, timeout=15)
            assert failed.returncode == 1 and "request failed" in failed.stderr
            assert len([e for e in events() if e[0] == "set"]) == 5
            assert not any(e[0] == "redetect" for e in events())

            named = env.copy()
            named["WMCTRLD_DDC_DISPLAY"] = "DP-2"
            command("brightness", "up", environment=named)
            opens = [e for e in events() if e[0] == "open"]
            assert [e[2] for e in opens] == ["1", "1", "1", "1", "1", "2"], opens
            assert all(e[1] == str(service.pid) for e in opens), opens
            assert len(messages) == 6 and osd_items(messages[5])[3] == "-", messages

            extra = root / "drm/card0-HDMI-A-1"
            extra.mkdir()
            (extra / "status").write_text("connected\n")
            command("brightness", "up")
            assert len([e for e in events() if e[0] == "redetect"]) == 1
            (connector / "edid").write_bytes(b"replacement display")
            command("brightness", "up")
            assert len([e for e in events() if e[0] == "redetect"]) == 2
            (root / "ddc-fail").touch()
            command("brightness", "down")
            assert len([e for e in events() if e[0] == "redetect"]) == 3

            other = root / "other-backlight/device"
            other.mkdir(parents=True)
            (other / "max_brightness").write_text("100\n")
            (other / "brightness").write_text("50\n")
            different = env.copy()
            different["WMCTRLD_SYSFS_ROOT"] = str(other.parent)
            command("brightness", "up", environment=different)
            assert (other / "brightness").read_text().strip() == "55"
            assert len([e for e in events() if e[0] == "init"]) == 1

            stop_service()
            command("brightness", "up")
            assert len([e for e in events() if e[0] == "init"]) == 2
            print(f"PASS: persistent DDC, hotplug recovery and one-shot fallback ({elapsed:.3f}s)")

            help_result = subprocess.run([str(binary), "--help"], env=env,
                                         capture_output=True, text=True, timeout=5)
            assert help_result.returncode == 0 and "--no-media-watch" in help_result.stdout
            rejected = subprocess.run([str(binary), "--no-media-watch", "media", "play-pause"],
                                      env=env, capture_output=True, text=True, timeout=5)
            assert rejected.returncode == 1 and "Usage" in rejected.stderr

            init_before = len([e for e in events() if e[0] == "init"])
            sets_before = len([e for e in events() if e[0] == "set"])
            messages_before = len(messages)
            warnings_before = service_log.read_text().count("media updates unavailable")
            with service_log.open("a") as output:
                service = subprocess.Popen([str(binary), "--no-media-watch"],
                                           env=env, stdout=output, stderr=output)
                pidfile.write_text(str(service.pid))
                deadline = time.monotonic() + 10
                while len([e for e in events() if e[0] == "init"]) < init_before + 1:
                    assert service.poll() is None, service_log.read_text()
                    assert time.monotonic() < deadline, service_log.read_text()
                    time.sleep(0.02)
                command("brightness", "up")
                assert len([e for e in events() if e[0] == "init"]) == init_before + 1
                assert len([e for e in events() if e[0] == "set"]) == sets_before + 1
                assert len(messages) == messages_before + 1 and "Brightness" in messages[-1]
                assert service_log.read_text().count("media updates unavailable") == warnings_before
                stop_service()
            print("PASS: --no-media-watch service mode")
        finally:
            stop_service()
            stop.set()
            thread.join(timeout=5)
            server.close()

    return 0


if __name__ == "__main__":
    sys.exit(main())
