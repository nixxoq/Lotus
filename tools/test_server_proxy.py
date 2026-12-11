#!/usr/bin/env python3
"""Exercise the bundled Caddy Compose service and an external HTTP proxy."""
import json
from pathlib import Path
import socket
import ssl
import subprocess
import tempfile
import time
import urllib.error
import urllib.request
import uuid


def main():
    root = Path(__file__).resolve().parents[1]
    project = "lotus-proxy-" + uuid.uuid4().hex[:10]

    def port():
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            return listener.getsockname()[1]

    with tempfile.TemporaryDirectory(prefix="lotus-proxy-") as temporary:
        temporary = Path(temporary)
        http_port, https_port = port(), port()
        env = temporary / "settings.env"
        env.write_text(f"LOTUS_PORT={http_port}\nLOTUS_DOMAIN=localhost\n")
        override = temporary / "ports.yaml"
        override.write_text(f"""services:
  server:
    environment:
      LOTUS_PUBLIC_URL: https://localhost:{https_port}
  caddy:
    ports: !override
      - '127.0.0.1:{https_port}:443'
""")
        compose = ["docker", "compose", "--project-name", project, "--env-file", str(env),
                   "-f", str(root / "compose.yaml"), "-f", str(root / "compose.https.yaml"), "-f", str(override)]

        def run(*args):
            result = subprocess.run(compose + list(args), capture_output=True)
            assert result.returncode == 0, result.stderr.decode(errors="replace")
            return result.stdout

        def request(path, method="GET", data=None, token=None):
            headers = {"Content-Type": "application/json"}
            if token:
                headers["Authorization"] = "Bearer " + token
                headers["X-Lotus-Generation"] = generation
            req = urllib.request.Request(f"https://localhost:{https_port}" + path,
                                         data=json.dumps(data).encode() if data else None,
                                         headers=headers, method=method)
            with urllib.request.urlopen(req, context=context, timeout=10) as response:
                return response.read()

        def ready():
            for attempt in range(50):
                try:
                    return json.loads(request("/api/v1/server-state"))["generation"]
                except (OSError, urllib.error.URLError):
                    if attempt == 49:
                        raise
                    time.sleep(0.2)

        try:
            run("up", "--detach", "--wait", "--wait-timeout", "120")
            certificate = run("exec", "-T", "caddy", "cat", "/data/caddy/pki/authorities/local/root.crt")
            ca = temporary / "ca.pem"
            ca.write_bytes(certificate)
            context = ssl.create_default_context(cafile=str(ca))
            generation = ready()
            assert b"Lotus" in request("/join")
            assert request("/join.js")
            account = json.loads(request("/api/v1/auth/register", "POST", {"username":"proxy", "password":"proxy account password"}))
            vault = json.loads(request("/api/v1/vaults", "POST", {"name":"HTTPS"}, account["token"]))
            invite = json.loads(request(f"/api/v1/vaults/{vault['id']}/invites", "POST", {"role":"viewer", "mode":"open"}, account["token"]))
            assert invite["url"].startswith(f"https://localhost:{https_port}/join#")
            # A real TLS WebSocket upgrade through Caddy, not only an HTTP request.
            with socket.create_connection(("localhost", https_port), timeout=5) as raw:
                with context.wrap_socket(raw, server_hostname="localhost") as websocket:
                    websocket.sendall((f"GET /api/v1/vaults/{vault['id']}/live HTTP/1.1\r\n"
                        f"Host: localhost:{https_port}\r\nAuthorization: Bearer {account['token']}\r\n"
                        f"X-Lotus-Generation: {generation}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
                    assert b"101 Switching Protocols" in websocket.recv(4096)
            run("up", "--detach", "--force-recreate", "--wait", "--wait-timeout", "120")
            assert run("exec", "-T", "caddy", "cat", "/data/caddy/pki/authorities/local/root.crt") == certificate
            assert ready() == generation
            # Replace only the proxy configuration with the documented external-proxy equivalent.
            external = temporary / "Caddyfile"
            external.write_text("localhost {\n tls internal\n reverse_proxy server:8080\n}\n")
            subprocess.run(compose + ["cp", str(external), "caddy:/tmp/lotus-Caddyfile"], check=True, capture_output=True)
            run("exec", "-T", "caddy", "caddy", "reload", "--config", "/tmp/lotus-Caddyfile", "--adapter", "caddyfile")
            assert json.loads(request("/health"))["status"] == "ok"
            print("PASS: bundled HTTPS, trusted local CA, invite origin, WebSocket upgrade, certificate persistence and external proxy configuration")
        finally:
            subprocess.run(compose + ["down", "--volumes"], capture_output=True)


if __name__ == "__main__":
    main()
