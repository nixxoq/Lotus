# Live Share invitations

The Linux server executable is `lotus-server`. When updating a deployment,
rename its configured `KB_*` settings to `LOTUS_*` and remove the old names
from the environment. Preserve the configured signing secret and storage path.
Set `LOTUS_DATABASE_PATH` explicitly to the existing SQLite file if you want
to reuse it. A fresh deployment defaults to `data/lotus-server.db` and refuses
that default when it detects the previous default database or its sidecars.

Set `LOTUS_PUBLIC_URL` to the canonical origin users can reach, for example
`https://notes.example.com`. The origin must serve `/join`, `/join.js` and the
existing API. If TLS terminates at a reverse proxy, route those paths to this
server and preserve WebSocket upgrades. Configure `LOTUS_TRUSTED_PROXIES` with the
actual proxy IPs when you want per-client rate limiting behind the proxy.
A loopback listener can generate local HTTP links without `LOTUS_PUBLIC_URL`.

A vault owner can make single-use Viewer or Editor invitations that expire
after 24 hours. The link grants access to the entire vault. Share a protected
link's password separately. Changing or disabling the vault's default
password invalidates pending invitations that depend on it. Enabling it
invalidates pending open invitations.

The landing page opens the desktop app or lets the recipient copy the link
into **Join shared vault**. Acceptance uses the recipient's authenticated
account. Once accepted, reconnects use normal account authentication.
Use **Remove member** to revoke an accepted invitation's access, including
active Live Share sessions.

On Linux, install the client and its desktop entry with `cmake --install build`.
For the browser button, install the executable in a directory on the desktop
session's `PATH` and register the handler with
`xdg-mime default lotus.desktop x-scheme-handler/lotus`.
Pasting the original link into **Join shared vault** also works with an
uninstalled client. Browser launch uses `lotus://join`.

Viewer receives remote updates and presence in the shared vault. **Edit personal
copy** opens a separate local workspace outside the shared folder. Local copies
preserve the note's Markdown bytes and remain independent of remote changes,
vault renames and member removal.

Deploy the server with SQLite migration 9 before clients that support
invitations. An existing database keeps its vaults, memberships and sync data.
