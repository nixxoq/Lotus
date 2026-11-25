#!/usr/bin/env python3
"""Run a private loopback attachment demo using the production Qt windows and sync worker."""

import argparse
import hashlib
import http.client
import http.server
import json
import math
import os
from pathlib import Path
import random
import secrets
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import wave
import zipfile
import zlib

REPOSITORY = Path(__file__).resolve().parents[1]
SERVER = REPOSITORY / "server/target/release/kb_server"
CLIENT = REPOSITORY / "build/client/attachment_demo"


def private_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as output:
        json.dump(value, output)
        output.flush()
        os.fsync(output.fileno())


def process_alive(root, name):
    path = root / "private" / (name + ".process.json")
    if not path.exists():
        return False
    identity = json.loads(path.read_text())
    try:
        fields = Path(f"/proc/{identity['pid']}/stat").read_text().rsplit(")", 1)[1].split()
        return fields[0] != "Z" and fields[19] == identity["start"]
    except (FileNotFoundError, ProcessLookupError):
        return False


def spawn(root, name, arguments, environment=None):
    with (root / (name + ".log")).open("ab", buffering=0) as log:
        process = subprocess.Popen(arguments, cwd=root, env=environment, stdin=subprocess.DEVNULL,
                                   stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    fields = Path(f"/proc/{process.pid}/stat").read_text().rsplit(")", 1)[1].split()
    private_json(root / "private" / (name + ".process.json"), {"pid": process.pid, "start": fields[19]})
    return process


def stop_process(root, name):
    if process_alive(root, name):
        identity = json.loads((root / "private" / (name + ".process.json")).read_text())
        os.kill(identity["pid"], signal.SIGTERM)
        for _ in range(60):
            if not process_alive(root, name):
                return
            time.sleep(0.05)
        if process_alive(root, name):
            os.kill(identity["pid"], signal.SIGKILL)


def free_port():
    with socket.socket() as handle:
        handle.bind(("127.0.0.1", 0))
        return handle.getsockname()[1]


def settings(root):
    return json.loads((root / "private/settings.json").read_text())


def start_server(root):
    if process_alive(root, "server"):
        return
    config = settings(root)
    environment = os.environ.copy()
    environment.update(KB_BIND_ADDRESS=f"127.0.0.1:{config['backend_port']}",
                       KB_DATABASE_PATH=str(root / "private/server.sqlite"),
                       KB_STORAGE_PATH=str(root / "private/server-storage"),
                       KB_JWT_SECRET=config["secret"], KB_PBKDF2_ITERATIONS="1000")
    process = spawn(root, "server", [str(SERVER)], environment)
    for _ in range(100):
        if process.poll() is not None:
            raise RuntimeError("Demo backend exited; see server.log")
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{config['backend_port']}/health", timeout=0.3) as response:
                if response.status == 200:
                    return
        except (OSError, urllib.error.URLError):
            time.sleep(0.05)
    raise RuntimeError("Demo server did not start; see server.log")


def serve_proxy(root):
    config = settings(root)

    class Proxy(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_):
            pass

        def forward(self):
            connection = http.client.HTTPConnection("127.0.0.1", config["backend_port"], timeout=20)
            try:
                length = int(self.headers.get("Content-Length", "0"))
                if length < 0 or length > 10 * 1024 * 1024:
                    self.send_error(413)
                    return
                slow = "/attachments/" in self.path and "/chunks" in self.path
                body = bytearray()
                while len(body) < length:
                    chunk = self.rfile.read(min(32768, length - len(body)))
                    if not chunk:
                        return
                    body.extend(chunk)
                    if slow and (root / "slow-transfer").exists():
                        time.sleep(0.015)
                headers = {key: value for key, value in self.headers.items()
                           if key.lower() not in {"host", "connection", "transfer-encoding"}}
                connection.request(self.command, self.path, bytes(body), headers)
                response = connection.getresponse()
                self.send_response(response.status)
                for key, value in response.getheaders():
                    if key.lower() not in {"connection", "transfer-encoding", "server", "date"}:
                        self.send_header(key, value)
                self.send_header("Connection", "close")
                self.end_headers()
                while chunk := response.read(32768):
                    self.wfile.write(chunk)
                    self.wfile.flush()
                    if slow and (root / "slow-transfer").exists():
                        time.sleep(0.015)
            except (BrokenPipeError, ConnectionResetError):
                pass
            except OSError:
                try:
                    self.send_error(503, "Demo backend is offline; use resume")
                except OSError:
                    pass
            finally:
                connection.close()
                self.close_connection = True

        do_GET = do_POST = do_PUT = do_PATCH = do_DELETE = forward

    server = http.server.ThreadingHTTPServer(("127.0.0.1", config["proxy_port"]), Proxy)
    server.daemon_threads = True
    server.serve_forever()


def png(width, height):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    pixels = bytearray()
    for y in range(height):
        pixels.append(0)
        for x in range(width):
            pixels.extend((x * 255 // width, y * 255 // height, (x + y) % 256))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b"")


def pdf():
    stream = b"BT /F1 18 Tf 50 760 Td (LocalFirstKB attachment sync test) Tj ET"
    objects = [b"<< /Type /Catalog /Pages 2 0 R >>", b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
               b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>",
               b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
               b"<< /Length " + str(len(stream)).encode() + b" >>\nstream\n" + stream + b"\nendstream"]
    output = bytearray(b"%PDF-1.4\n")
    offsets = [0]
    for number, value in enumerate(objects, 1):
        offsets.append(len(output))
        output.extend(f"{number} 0 obj\n".encode() + value + b"\nendobj\n")
    xref = len(output)
    output.extend(f"xref\n0 {len(offsets)}\n0000000000 65535 f \n".encode())
    for offset in offsets[1:]:
        output.extend(f"{offset:010} 00000 n \n".encode())
    output.extend(f"trailer\n<< /Size {len(offsets)} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode())
    return bytes(output)


def prepare(root, *, live=False):
    root.mkdir(mode=0o700, parents=True, exist_ok=False)
    for name in ("private", "CLIENT-A/assets", "CLIENT-B", "to-import"):
        (root / name).mkdir(parents=True, mode=0o700)
    if not live:
        (root / "slow-transfer").touch()
    assets = root / "CLIENT-A/assets"
    (assets / "Схема проекта.png").write_bytes(png(320, 180))
    (assets / "report.pdf").write_bytes(pdf())
    (assets / "таблица.csv").write_text("id,описание,значение\n1,Кириллица,42\n2,Unicode 😀,123\n", encoding="utf-8")
    (assets / "empty.bin").write_bytes(b"")
    generator = random.Random(20261026)
    with (assets / "large-24MiB.bin").open("wb") as output:
        for _ in range(24):
            output.write(generator.randbytes(1024 * 1024))
        output.write(b"final-short-chunk\x00\xff")
    with zipfile.ZipFile(assets / "bundle.zip", "w") as archive:
        archive.writestr("README.txt", "Real ZIP attachment with Unicode filename: данные.csv")
        archive.writestr("данные.csv", "id,value\n1,42\n")
    (root / "to-import/После старта.png").write_bytes(png(160, 100))
    (root / "to-import/Счёт 2026.pdf").write_bytes(pdf())
    with (root / "to-import/import-me-18MiB.bin").open("wb") as output:
        for _ in range(18):
            output.write(generator.randbytes(1024 * 1024))
        output.write(b"resume-this-upload\x00\xff")
    with wave.open(str(root / "to-import/tone.wav"), "wb") as output:
        output.setparams((1, 2, 8000, 8000, "NONE", "not compressed"))
        output.writeframes(b"".join(struct.pack("<h", int(8000 * math.sin(2 * math.pi * 440 * i / 8000))) for i in range(8000)))
    (root / "CLIENT-A/00-START-HERE.md").write_text("""# Attachment sync: CLIENT-A and CLIENT-B

Второе окно получает эту заметку и файлы с локального сервера.
Открой **Tools > Attachments...** в обоих окнах: там видны пути, offsets, refs и ошибки.
Передача специально замедлена, чтобы можно было проверить Cancel Transfer и восстановление.

![Схема](assets/%D0%A1%D1%85%D0%B5%D0%BC%D0%B0%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82%D0%B0.png)

- [PDF report](assets/report.pdf)
- [CSV с кириллицей](assets/%D1%82%D0%B0%D0%B1%D0%BB%D0%B8%D1%86%D0%B0.csv)
- [ZIP](assets/bundle.zip)
- [Large binary, 24 MiB plus tail](assets/large-24MiB.bin)
- [Empty binary](assets/empty.bin)

## Попробуй добавить файл

Tools > Add Attachment...: выбери файл из соседней папки `to-import`.
Он скопируется в assets/ и вставится ссылкой в текущую заметку. Ctrl+S сохраняет Markdown; F5 запускает синхронизацию.
Проверь, что файл и ссылка появились во втором окне.

## Отмена и изменение

Cancel Transfer отменяет передачу, сохраняя локальный файл. Состояние отмены сохраняется после перезапуска.
Для новой передачи отменённого или изменённого опубликованного файла используй новое имя через Add Attachment.
Опубликованные вложения immutable: существующие независимые локальные байты не перезаписываются.

Полная инструкция и команды offline/resume/fast/check находятся в README.md в корне демо.
""", encoding="utf-8")
    manifest = [{"path": str(path.relative_to(root / "CLIENT-A")), "size": path.stat().st_size,
                 "sha256": hashlib.sha256(path.read_bytes()).hexdigest()} for path in sorted(assets.iterdir())]
    (root / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")
    backend = free_port()
    config = {"backend_port": backend, "secret": secrets.token_hex(32)}
    if live:
        config["live"] = True
    else:
        proxy = free_port()
        while proxy == backend:
            proxy = free_port()
        config["proxy_port"] = proxy
    private_json(root / "private/settings.json", config)
    start_server(root)
    if not live:
        spawn(root, "proxy", [sys.executable, str(Path(__file__).resolve()), "proxy", str(root)])
    endpoint = f"http://127.0.0.1:{backend if live else proxy}"

    def request(path, body, token=None):
        headers = {"Content-Type": "application/json"}
        if token:
            headers["Authorization"] = "Bearer " + token
        req = urllib.request.Request(endpoint + path, json.dumps(body).encode(), headers)
        for _ in range(30):
            try:
                with urllib.request.urlopen(req, timeout=5) as response:
                    data = response.read()
                    return json.loads(data) if data else None
            except urllib.error.HTTPError:
                raise
            except urllib.error.URLError:
                time.sleep(0.05)
        raise RuntimeError("Demo HTTP endpoint did not start")

    auth = request("/api/v1/auth/register", {
        "username": "demo_alice" if live else "demo_" + secrets.token_hex(6),
        "password": secrets.token_urlsafe(24),
        "device_name": "Live Share demo" if live else "Manual attachment demo",
    })
    vault = request("/api/v1/vaults", {"name": "Live Share demo" if live else "Attachment manual demo"}, auth["token"])
    private_json(root / "private/session.json", {"endpoint": endpoint, "token": auth["token"], "vault_id": vault["id"]})
    if live:
        peer = request("/api/v1/auth/register", {
            "username": "demo_bob", "password": secrets.token_urlsafe(24), "device_name": "Live Share demo",
        })
        request(f"/api/v1/vaults/{vault['id']}/members", {"user_id": peer["user_id"], "role": "editor"}, auth["token"])
        private_json(root / "private/session-b.json", {"endpoint": endpoint, "token": peer["token"], "vault_id": vault["id"]})
        (root / "README.md").write_text(
            """# LocalFirstKB Live Share demo

CLIENT-A (demo_alice) and CLIENT-B (demo_bob) connect directly to one local server.
Open **Workspace demo / Projects / Launch checklist** in both windows.
Type or select text in one window and watch the other without pressing F5.
The repository's docs/workspace_demo.md describes offline/resume and verification.
Save before stopping the demo. Keep private/ outside both vaults.
""", encoding="utf-8")
        return
    command = f"python3 {Path(__file__).resolve()}"
    (root / "README.md").write_text(f"""# LocalFirstKB attachment demo

Два окна используют настоящий Qt MainWindow/SyncWorker и локальный Rust-сервер. В CLIENT-A подготовлены PNG, PDF, CSV, ZIP, пустой binary и binary 24 MiB с коротким финальным чанком. CLIENT-B начинает пустым.

- Tools > Attachments... показывает состояние и байтовые offsets. F5 запускает очередной sync; автоматический цикл — раз в 5 секунд.
- Tools > Add Attachment... импортирует файл из `{root / 'to-import'}` и вставляет ссылку. Сохрани заметку Ctrl+S.
- `to-import/import-me-18MiB.bin` подходит для личной проверки cancel/offline/resume после начальной передачи.
- PNG показывается внутри заметки. PDF/CSV можно открыть по ссылке; неизвестные binary открывают папку.
- Cancel Transfer сохраняет локальный файл и отмену после restart. Для новой передачи используй новое имя.
- Серверные файлы immutable: редактирование уже опубликованного файла под тем же именем вызывает видимый конфликт без перезаписи.

## Команды

`{command} offline {root}` — остановить только backend демо во время передачи.

`{command} resume {root}` — снова запустить тот же сервер и продолжить передачу. Нажми F5 в обоих окнах; offsets должны продолжиться.

`{command} fast {root}` — убрать искусственное замедление.

`{command} slow {root}` — вернуть замедление (около 0.5 секунды на 1 MiB, только attachment chunks).

`{command} check {root}` — сравнить SHA-256 файлов CLIENT-A и CLIENT-B.

`{command} open {root}` — снова открыть два окна после обычного закрытия. Сохрани правки перед закрытием.

`{command} stop {root}` — остановить только процессы этого демо. Сохрани правки перед командой.

manifest.json содержит исходные размеры и SHA-256. private/ содержит только локальные demo sessions и server state с закрытыми правами; эта папка находится вне обоих vault и не синхронизируется. Не публикуй её.
Данные расположены в /tmp и могут исчезнуть после перезагрузки. Рабочие заметки не используются.
""", encoding="utf-8")


def open_windows(root):
    start_server(root)
    if settings(root).get("live"):
        for name, vault in (("client-a", "CLIENT-A"), ("client-b", "CLIENT-B")):
            open_client(root, name, vault)
        return
    if not process_alive(root, "proxy"):
        spawn(root, "proxy", [sys.executable, str(Path(__file__).resolve()), "proxy", str(root)])
    open_client(root, "client")


def open_client(root, name, *arguments):
    if not process_alive(root, name):
        environment = {**os.environ, "QT_QPA_PLATFORM": os.environ.get("QT_QPA_PLATFORM", "xcb")}
        process = spawn(root, name, [str(CLIENT), str(root), *arguments], environment)
        time.sleep(0.8)
        if process.poll() is not None:
            raise RuntimeError(f"Demo client did not start; see {name}.log")


def stop_demo(root):
    for name in ("client", "client-a", "client-b", "proxy", "server"):
        stop_process(root, name)


def check(root):
    def digest(path):
        with path.open("rb") as handle:
            return hashlib.file_digest(handle, "sha256").digest()
    pending = []
    for source in sorted((root / "CLIENT-A/assets").rglob("*")):
        if source.is_file() and not source.is_symlink():
            relative = source.relative_to(root / "CLIENT-A")
            target = root / "CLIENT-B" / relative
            if target.is_symlink() or not target.is_file() or digest(source) != digest(target):
                pending.append(str(relative))
    print("All attachment hashes match" if not pending else "Pending/conflicting: " + ", ".join(pending))
    return int(bool(pending))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["create", "open", "offline", "resume", "fast", "slow", "check", "stop", "proxy"])
    parser.add_argument("root", nargs="?")
    args = parser.parse_args()
    if args.action == "create":
        if not SERVER.exists() or not CLIENT.exists():
            raise RuntimeError("Build first: cmake --build build --target attachment_demo test_real_sync -j 2")
        root = Path(args.root) if args.root else Path(tempfile.mkdtemp(prefix="localfirstkb-attachments-"))
        if not args.root:
            root.rmdir()
        prepare(root)
        open_windows(root)
        print("DEMO_ROOT=" + str(root))
        return 0
    if not args.root:
        parser.error("root is required")
    root = Path(args.root).resolve()
    if args.action == "proxy":
        serve_proxy(root)
    elif args.action == "open":
        open_windows(root)
    elif args.action == "offline":
        stop_process(root, "server")
    elif args.action == "resume":
        start_server(root)
    elif args.action == "fast":
        (root / "slow-transfer").unlink(missing_ok=True)
    elif args.action == "slow":
        (root / "slow-transfer").touch()
    elif args.action == "check":
        return check(root)
    elif args.action == "stop":
        stop_demo(root)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
