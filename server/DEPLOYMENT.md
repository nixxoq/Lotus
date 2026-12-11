# Running a Lotus server

The server runs on Linux. Build it locally with Docker Engine and the Compose plugin; a host Rust installation is unnecessary. Run the following commands from the repository root:

```sh
docker compose up --build --detach --wait
docker compose ps
```

Enter `http://127.0.0.1:8080` in the desktop client's Live Share sign-in dialog. Register two different accounts, create a shared vault with the first, and use its invitation to join from the second. Each client must use a different local folder. Open the same note in both clients and check typing, presence and attachments. Existing desktop clients need the E6 update before reconnecting to a restored server.

The default published port accepts connections only from the server host. To change it, create a private `.env` with `LOTUS_PORT=18081`, then recreate the service. The image runs as UID/GID 10001. SQLite, attachment chunks, note history, instance settings and the generated signing key live in the `server-data` named volume. Ordinary container recreation preserves them. `docker compose stop` stops services without deleting data. Do not use `down --volumes` on a real deployment.

The runtime filesystem is read-only apart from the private data volume and temporary memory filesystem. Initialization creates the key once; a missing key on an existing instance is an error. The image uses a pinned Rust compiler and locked Cargo dependencies, with pinned runtime and Caddy base images. Set `LOTUS_REVISION` to your source revision when building if you want it in the image label. Own server images are not downloaded from a registry.

## Optional lotusctl

The executable `./lotusctl` needs Python 3 and Docker Compose. It uses the same services and volumes as direct Compose commands:

```sh
./lotusctl init
./lotusctl up
./lotusctl status
./lotusctl logs --follow
./lotusctl stop
```

`init` writes `.env` once and builds the image. `up` waits for readiness and prints the client URL. Use `--project-name other-name` for a separate installation and `--env-file /path/to/settings.env` for a separate configuration. Keep the same project name, configuration and HTTPS flag for later maintenance commands.

## HTTPS with the included Caddy

Point a public DNS name at this server and allow TCP ports 80/443 (UDP 443 is optional for HTTP/3). Create `.env` containing `LOTUS_DOMAIN=notes.example.org`, then run:

```sh
docker compose -f compose.yaml -f compose.https.yaml up --build --detach --wait
```

The desktop URL is `https://notes.example.org`. Caddy obtains and renews certificates. Its certificate and configuration volumes survive recreation. It forwards the API, browser invitation page and WebSocket traffic to Lotus. The server trusts only Caddy's configured container address for forwarded client information. The dedicated proxy subnet defaults to `172.30.19.0/24`, with Caddy at `.2` and Lotus at `.3`; choose another subnet and matching distinct `LOTUS_CADDY_IP` and `LOTUS_SERVER_IP` if that range overlaps your network.

The equivalent wrapper commands are `./lotusctl --https init --domain notes.example.org` and `./lotusctl --https up`. Keep `--https` on backup, restore, stop and other commands for that installation. Readiness confirms that Lotus can access its database; public certificate issuance additionally requires working DNS and network access. Check Caddy logs if HTTPS is not reachable.

## An existing reverse proxy

Run the base Compose configuration and set `LOTUS_PUBLIC_URL=https://notes.example.org` in `.env`. Forward the complete origin to the loopback listener, including WebSocket upgrades and `/join` and `/join.js`. A proxy on another machine requires a deliberately configured private listener or tunnel; the default host port remains loopback-only.

If forwarding client IPs, set `LOTUS_TRUSTED_PROXIES` to the exact peer IP addresses Lotus actually sees, not a public client IP or a broad subnet. This may be the Docker bridge gateway for a proxy running on the host. Otherwise leave it empty and forwarded headers are ignored. Invite links use `LOTUS_PUBLIC_URL`; a proxy-supplied Host header cannot change their destination.

## Online backup

```sh
./lotusctl backup /safe/location/server.lotus-backup
```

This keeps the server running. SQLite's incremental Backup API copies a consistent snapshot through a separate connection while normal writes continue. The archive includes completed attachments, pending chunks and offsets, document history, membership, the matching signing key and instance settings. A short read transaction pins the database snapshot; it is released before hashing and exporting the archive. Copying has a 120-second deadline, and progress goes to stderr. Cancelling or a failed output leaves no published backup through lotusctl. A hard process kill can leave private staging data, which the next offline initialization removes.

Archives contain secrets and are not encrypted. `lotusctl` writes a new file with mode 0600, flushes it and publishes it without overwriting an existing backup. Store it somewhere private. The database and manifest have SHA-256 checksums, and restore also checks SQLite integrity, foreign keys and format/schema compatibility. These checks detect damage; they are not an authenticity signature. Use only backups you trust. History retention and journal compaction do not remove backup files.

Direct Compose supports the same operation. The shell redirect must use private permissions; write a temporary file and publish it only after the command succeeds:

```sh
umask 077
docker compose run --rm --no-deps -T server backup > server.backup.tmp && mv -n server.backup.tmp server.lotus-backup
docker compose run --rm --no-deps -T server verify < server.lotus-backup
```

Apply the same Compose project, environment file and HTTPS overlay as your running installation. Slow output can delay export; cancellation is checked between writes. Never interrupt SQLite by replacing its files while the serving process is running.

## Restore at the same address

```sh
./lotusctl restore /safe/location/server.lotus-backup
```

The wrapper validates the archive while the server is still running, asks you to confirm replacement, stops services, restores, and resumes services if they were previously running. `--yes` supplies explicit confirmation for unattended operation. A damaged archive fails before stopping the running server. Direct maintenance commands are:

```sh
docker compose run --rm --no-deps -T server verify < server.lotus-backup
docker compose stop
docker compose run --rm --no-deps -T server restore --confirm < server.lotus-backup
docker compose up --detach --wait
```

Restore stages and flushes a complete new instance before publishing a durable restore intent. It retains the previous instance in a private `.before-<UUID>` directory inside the volume. Interrupted publication rolls forward on the next startup. Restore refuses to replace an instance while a serving process or backup holds the instance lock. Retained instances are not removed automatically; account for their disk use.

Every restore gets a new synchronization generation, including repeated restore of the same archive. A normal restart keeps it. Old HTTP requests, chunk uploads and WebSocket handshakes are rejected before they can modify recovered state. Updated clients recheck access and automatically merge the restored documents with their durable local CRDT state. This includes edits already acknowledged after the backup was made, not only edits still in an offline queue. Local input is preserved, and lost responses and retries must not duplicate edits. A restored server can consequently regain changes newer than the backup when clients reconnect; it is not a forced rollback of every client.

Accounts, passwords and membership return to the backup's state. A client without access to that restored state retains its local data and stops uploading. A client with an expired token signs in again. If a signing identity or vault is absent from the backup, the client cannot invent access. Old clients receive `CLIENT_UPGRADE_REQUIRED` after restore. Deploy updated clients and the new server protocol before using recovery on a shared installation.

Text changes merge automatically. Ambiguous old rename/delete metadata is preserved for review instead of overwriting a different rename in the new generation; old version numbers cannot establish ordering after a restore. If an Editor becomes a Viewer in the restored membership, Lotus keeps divergent local edits in private recovery storage and displays the server's read-only content. Separate Viewer copies remain local.

Restore into another project uses the same archive but an independent data volume. Keep the original instance stopped when deliberately moving the service to its old public address. Environment overrides, including the public URL and proxy settings, remain operator-controlled and take precedence over archived defaults. Caddy certificate volumes are separate from the Lotus archive; preserve those volumes or let Caddy issue certificates again.

## Verification

`python3 tools/test_server_deployment.py` creates its own uniquely named temporary Compose deployment and deletes only that test deployment afterwards. It checks real accounts, invitation redemption, metadata/history/attachment retention, online backup, damaged archive rejection, non-root execution, recreation and same-address restore. The Rust operator/recovery suites exercise concurrent writes, lock exclusion, checksums, stable generations and interrupted publication. The desktop integration suite covers automatic merging after native server restore.
