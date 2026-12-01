# Sync journal compaction

A vault owner can publish a snapshot of one live note by sending an authenticated
`POST /api/v1/sync/compact/{document_id}`. The response contains its snapshot
metadata, `through_delta_id`, and `pruned_through_delta_id`. The boundary uses
the server's global delta IDs, filtered to that note.

## Rollout

1. Deploy the server with the default `LOTUS_SYNC_PRUNE=0`. Call the endpoint on a
   test note. Verify that the snapshot can be downloaded and the entire
   journal can still be pulled.
2. Upgrade the clients that synchronize the vault. Verify bootstrap and
   recovery on a test server with `LOTUS_SYNC_PRUNE=1`.
3. Enable `LOTUS_SYNC_PRUNE=1` on the updated server. A successful compaction call
   can now delete the rows covered by the snapshot. The setting applies to the
   server, and each compaction call acts on one document. Take a database backup
   before the first prune.

Setting the option back to `0` prevents subsequent pruning. Existing prune
boundaries remain in effect. A legacy client behind a boundary receives HTTP
409 `CLIENT_UPGRADE_REQUIRED`. A legacy client already at or beyond it can
continue pulling deltas. User revision history lives separately and has no
automatic deletion policy.

## Bootstrap protocol

- Send `snapshot=1` with the ordinary pull request to advertise support.
- If the cursor is behind the prune floor, the response has a
  `bootstrap_snapshot` with `id`, `through_delta_id`, `total_size`, and
  `sha256`. That response contains no deltas.
- Read `GET /api/v1/sync/snapshot-chunks/{document_id}/{id}?offset=N` at aligned
  1 MiB offsets. The body is binary. Verify the final size and SHA-256 before
  merging it and committing the snapshot boundary to the client checkpoint.
- A superseded snapshot or a delta chunk removed after it was listed returns
  HTTP 409 `SNAPSHOT_REQUIRED`. Start a fresh pull at the durable cursor.

The snapshot and its boundary are written atomically. The server then commits
the retry receipts, prune floor, and deletions in a separate transaction.
Repeating the endpoint after an interruption can reuse the published snapshot.
The database keeps a digest for each deleted keyed delta and each of its aligned
chunks to validate later retries and return the original delta ID.
