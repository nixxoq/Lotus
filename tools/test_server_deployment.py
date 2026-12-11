#!/usr/bin/env python3
"""Real Compose/lotusctl smoke test; owns and removes only its unique test project."""
import json
import hashlib
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import urllib.error
import urllib.request
import uuid


def main():
    root = Path(__file__).resolve().parents[1]
    project = "lotus-e6-" + uuid.uuid4().hex[:10]
    with tempfile.TemporaryDirectory(prefix="lotus-deployment-") as temporary:
        temporary = Path(temporary)
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            port = listener.getsockname()[1]
        env_file = temporary / "compose.env"
        env_file.write_text(f"LOTUS_PORT={port}\n")
        ctl = [str(root / "lotusctl"), "--project-name", project, "--env-file", str(env_file)]
        compose = ["docker", "compose", "--project-name", project, "--env-file", str(env_file), "-f", str(root / "compose.yaml")]
        base = f"http://127.0.0.1:{port}"

        def run(command, **kwargs):
            result = subprocess.run(command, capture_output=True, check=False, **kwargs)
            if result.returncode:
                raise AssertionError(f"{command}: {result.stderr.decode(errors='replace')}")
            return result.stdout

        generation = ""

        def request(method, path, body=None, token=None, expected=200, stamp=None):
            headers = {"X-Lotus-Generation": stamp or generation}
            if token:
                headers["Authorization"] = "Bearer " + token
            data = json.dumps(body).encode() if body is not None else None
            if data is not None:
                headers["Content-Type"] = "application/json"
            req = urllib.request.Request(base + path, data=data, headers=headers, method=method)
            try:
                response = urllib.request.urlopen(req, timeout=5)
            except urllib.error.HTTPError as error:
                response = error
            content = response.read()
            assert response.code == expected, (response.code, expected, content)
            assert response.headers.get("X-Lotus-Generation")
            return json.loads(content) if content else None

        try:
            run(compose + ["up", "--detach", "--wait", "--wait-timeout", "120"])
            assert run(compose + ["exec", "-T", "server", "id", "-u"]).strip() == b"10001"
            generation = request("GET", "/api/v1/server-state")["generation"]
            owner = request("POST", "/api/v1/auth/register", {"username": "owner", "password": "password for deployment"}, expected=201)
            peer = request("POST", "/api/v1/auth/register", {"username": "peer", "password": "password for deployment"}, expected=201)
            vault = request("POST", "/api/v1/vaults", {"name": "Docker verification"}, owner["token"], 201)
            invite = request("POST", f"/api/v1/vaults/{vault['id']}/invites", {"role":"editor", "mode":"custom", "password":"join password"}, owner["token"], 201)
            request("POST", "/api/v1/invites/redeem", {"token":invite["url"].split("#")[1], "password":"join password"}, peer["token"])
            note = request("POST", f"/api/v1/vaults/{vault['id']}/documents", {"path":"Unicode заметка.md"}, owner["token"], 201)
            asset_id = str(uuid.uuid4())
            request("POST", f"/api/v1/vaults/{vault['id']}/attachments", {"id":asset_id, "path":"assets/empty.bin", "total_size":0, "sha256":hashlib.sha256(b"").hexdigest()}, owner["token"])
            revision_id = str(uuid.uuid4())
            request("POST", f"/api/v1/documents/{note['id']}/revisions", {"id":revision_id,"kind":"save", "created_at":int(time.time()),"total_size":0,"sha256":hashlib.sha256(b"").hexdigest()}, owner["token"])
            archive = temporary / "server.lotus-backup"
            run(ctl + ["backup", str(archive)])
            assert archive.stat().st_mode & 0o077 == 0
            assert request("GET", "/health")["status"] == "ok"
            refused = subprocess.run(ctl + ["backup", str(archive)], capture_output=True)
            assert refused.returncode != 0
            corrupt = temporary / "bad.backup"
            corrupt.write_bytes(b"not a backup")
            refused = subprocess.run(ctl + ["restore", str(corrupt), "--yes"], capture_output=True)
            assert refused.returncode != 0
            assert request("GET", "/health")["status"] == "ok"
            request("POST", f"/api/v1/vaults/{vault['id']}/documents", {"path":"after backup.md"}, owner["token"], 201)
            run(compose + ["up", "--detach", "--force-recreate", "--wait", "--wait-timeout", "120"])
            assert request("GET", "/api/v1/server-state")["generation"] == generation
            run(ctl + ["restore", str(archive), "--yes"])
            old = generation
            generation = request("GET", "/api/v1/server-state")["generation"]
            assert generation != old
            stale = request("GET", "/api/v1/vaults", token=owner["token"], expected=409, stamp=old)
            assert stale["error"] == "SERVER_RESTORED"
            docs = request("GET", f"/api/v1/vaults/{vault['id']}/documents", token=peer["token"])
            assert [doc["id"] for doc in docs] == [note["id"]]
            assert request("GET", f"/api/v1/vaults/{vault['id']}/attachments/{asset_id}", token=peer["token"])["state"] == "published"
            assert request("GET", f"/api/v1/documents/{note['id']}/revisions", token=peer["token"])["revisions"][0]["id"] == revision_id
            # The signing identity and accounts survived; ordinary stop also keeps data.
            run(ctl + ["stop"])
            run(compose + ["up", "--detach", "--wait", "--wait-timeout", "120"])
            assert request("GET", "/api/v1/server-state")["generation"] == generation
            print("PASS: non-root Compose deployment, online backup, corrupt archive rejection, recreation, same-address restore, generation fence and membership")
        finally:
            subprocess.run(compose + ["down", "--volumes"], capture_output=True)


if __name__ == "__main__":
    main()
