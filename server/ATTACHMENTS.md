# Attachment transfer API

C6 server foundation. Client transfer scheduling, local attachment publication, reference reconciliation and UI are still pending.

All routes use the existing bearer authentication. Every operation checks current membership of the route's vault. Viewers can read published metadata and chunks; uploads require owner/editor permission. Only the original uploader can mutate a transfer or read its incomplete/cancelled metadata. Neither a SHA-256 hash nor an attachment UUID authorizes access.

## Transfer identity and limits

A caller chooses an attachment UUID and submits its immutable relative path, byte size and lowercase SHA-256. The UUID binds those values, vault and uploader. Exact retries return the current durable offset and state; changed metadata or bytes return `409 IDEMPOTENCY_CONFLICT`. Published transfers are immutable.

Files contain arbitrary binary bytes, including empty files. Maximum size is 256 MiB; chunks are exactly 1 MiB except the final chunk. Offsets must be multiples of 1 MiB. Every acknowledged offset commits atomically with its chunk bytes in SQLite WAL using `synchronous=FULL`. Process-crash recovery is tested; physical power-loss testing remains E4.

Incomplete attachment and delta uploads share reservations: 256 MiB/user, 512 MiB globally, 512 active transfers. Attachment reservations expire after 24 hours without an accepted chunk, when upload processing runs. Expiration/cancellation removes staged chunks and retains a cancelled UUID tombstone; delayed retries cannot resurrect it. Use a new UUID to restart. There is no automatic deletion of published attachments.

Paths reuse document containment, reserved-name and Unicode comparison rules. Attachments and Markdown documents share the vault path namespace, including parent/child conflicts and directory spelling. A staged attachment reserves its destination until cancellation/expiration. No client-supplied path becomes a server filesystem path.

## Endpoints

Base: `/api/v1/vaults/{vault_id}/attachments`.

- `POST /`: JSON `{ "id": "UUID", "path": "assets/picture.png", "total_size": 123, "sha256": "64 lowercase hex characters" }`. Returns metadata with `202` while uploading, or `200` when published. Repeating this request resumes discovery of `next_offset`. An empty file publishes immediately after validating the empty SHA-256.
- `GET /?after_id=UUID&limit=100`: published metadata ordered by UUID, `{ "attachments": [...], "has_more": false }`. Default limit 100, maximum 1000. Advance `after_id` to the last returned UUID. This is catalog pagination, not a snapshot; clients must reconcile concurrent additions on a subsequent scan.
- `GET /{attachment_id}`: metadata for one transfer. Published metadata is readable by any vault member; incomplete/cancelled metadata is restricted to its uploader.
- `PUT /{attachment_id}/chunks?offset=N`: raw `application/octet-stream` request, at most 1 MiB. Returns metadata with `202` for an incomplete transfer and `200` after publication. A repeated acknowledged chunk must match its stored bytes exactly, including after publication. A skipped offset returns `409 OFFSET_CONFLICT`; query the metadata to resume.
- `GET /{attachment_id}/chunks?offset=N`: at most 1 MiB of raw `application/octet-stream`, only for published transfers. Response headers: `X-Attachment-Offset`, `X-Attachment-Next-Offset`, `X-Attachment-Size`, `X-Attachment-Sha256`; `Cache-Control: no-store` and `X-Content-Type-Options: nosniff`. The final response may contain fewer bytes. Empty files require no chunk requests. Missing/out-of-range chunks return 404; invalid alignment/ranges return 400. Clients must verify the complete size/hash before publishing locally, and persist their own download offsets.
- `DELETE /{attachment_id}`: cancel an incomplete transfer, returning 204. Repeated cancellation returns 204. Cancelling a published attachment returns `409 ATTACHMENT_PUBLISHED` and preserves all bytes.

Metadata: `{ "id", "vault_id", "path", "total_size", "sha256", "next_offset", "state", "created_at" }`. State is `uploading`, `published` or `cancelled`; `created_at` is Unix seconds. Membership/role denial follows the existing API's 401 contract.

The final chunk is staged inside the publication transaction. SHA-256 verification reads one stored chunk at a time, without decoding CRDT bytes or assembling the whole file in memory. A size/hash failure rolls back the final chunk, leaves the previously committed prefix unchanged and exposes nothing in the published catalog. If an earlier chunk is corrupt, cancel and restart with a new UUID. SQLite transaction recovery provides publication reconciliation; there are no server-side temporary filenames to clean up. Attachment handlers dispatch blocking database/hash work off the async executor.

## Verification

`cargo test --offline --test attachment_tests` covers binary transfer/retries, final hash rollback, child-process exit after an HTTP acknowledgement, reopen/resume and lost publication replies, cancellation/expiration, viewer/revoked/cross-vault denial, portable paths/catalog conflicts, limits, pagination and concurrent publication retries. Run from `server/`.
