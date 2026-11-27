# Workspace, Live Share and attachment demo

The demo opens two production Qt windows against one private loopback Rust server. Each window has its own local vault. It reuses `tools/attachment_demo.py` for accounts, processes and attachment verification. Your working vault is not used.

## Build and start

Run from the repository root:

```sh
cmake --build build --target attachment_demo test_real_sync -j 2
python3 tools/workspace_demo.py create
```

Qt WebSockets is required alongside the Qt 6 development packages.

Keep the printed `DEMO_ROOT=/tmp/localfirstkb-workspace-...` path. Substitute it for `/tmp/DEMO` below. Files in `/tmp` may disappear after reboot. `private/` contains local demo credentials and server state; keep it outside vaults and do not publish it.

The first note is the attachment introduction. Expand **Workspace demo** in the file sidebar and open **01-Workspace tour** for the visual walkthrough. CLIENT-B receives the notes and assets through synchronization. For fixture/server setup without GUI windows, use `create --no-open`, then `open /tmp/DEMO` when ready.

To reuse an existing attachment demo without replacing its files:

```sh
python3 tools/workspace_demo.py populate /tmp/DEMO
python3 tools/workspace_demo.py open /tmp/DEMO
```

`populate` skips every existing fixture, including edited notes. `workspace-fixtures.json` records original fixture sizes and SHA-256 values. It is reference data, not a requirement that your edited notes remain unchanged.

## Try Live Share

```sh
python3 tools/workspace_demo.py create --live
```

This launches CLIENT-A as `demo_alice` and CLIENT-B as `demo_bob` in separate Qt processes. Both accounts connect directly to the same loopback server and share its demo vault. The two local vaults remain separate. The attachment proxy and artificial delay are used by the regular demo. Use `create --live --no-open` to prepare the live demo, then `open /tmp/DEMO` to launch the clients.

1. Wait for **Live connected** and open **Workspace demo > Projects > Launch checklist** in both windows. Type in CLIENT-A and leave CLIENT-B idle. CLIENT-B should update while typing and after **Ctrl+S** without pressing F5.
2. Select text or move the caret in one window. The other window shows the participant's selection or caret, and hovering over the caret shows the account name. Try Source, Live Preview, Reading, and split groups.
3. Insert text at the same location from both windows. After they converge, undo in each window. Each undo removes that participant's edit. Save and confirm both files contain the same text.
4. Run `python3 tools/workspace_demo.py offline /tmp/DEMO`. Both windows should report HTTP fallback and clear peer cursors. Type in one window, then run `python3 tools/workspace_demo.py resume /tmp/DEMO`. The edit and fresh presence should reach the other window automatically.

Run the automated two-process scenario to see save, typing, and reconnect timings:

```sh
QT_QPA_PLATFORM=offscreen build/client/tests/test_real_sync test_idle_peer_receives_saved_checklist
```

Run the full real-server suite with `ctest --test-dir build -R '^test_real_sync$' --output-on-failure`. Both commands need access to local loopback.

## Try the workspace

- Single-click a file for a temporary preview tab. Double-click the tab to pin it; editing pins it too. Drag tabs to reorder them.
- Use **Source**, **Reading** and **Live Preview** in the note header, or press **Ctrl+Alt+1**, **Ctrl+Alt+2** and **Ctrl+Alt+3** respectively. Edit Markdown directly in Source or formatted text and table cells in Live Preview. Reading is read only.
- Open **Workspace demo > Reference > English vocabulary** to compare the same two tables in all three modes. Edit a cell, press **Tab** to move to the next one, and save. The empty row and the separate **Phrases** heading stay intact.
- In Live Preview, press **Enter** to move down a column or append a row at the bottom. Press **Shift+Enter** for a line break in a cell. Hover just below the table to show **+** for adding a row. Hover just outside its right edge to show **+** for adding a column.
- Hover above a column to show its drag handle. Drag to reorder the column, or hold **Shift** when starting the drag to move the whole table to another block boundary. The outline marks what will move, and the accent line marks the drop position. **Esc** cancels the drag, and **Undo** reverses a completed move in one step.
- Edit two notes, switch with **Ctrl+Tab** / **Ctrl+Shift+Tab**, and return. Unsaved content must remain. **Ctrl+S** saves; **Ctrl+W** closes the current view. Closing the last dirty view offers Save/Discard/Cancel.
- Open **View > Workspace > Split right** (**Ctrl+\**) or **Split down**. Show one note in Source and another view of that note in Reading. Text and undo history are shared; cursors and scroll positions belong to each view.
- Use **Move tab to next group**, **Close group**, and **Focus next group** (**Ctrl+Alt+Right**) under **View > Workspace**. Closing one view must keep another view of that note alive.
- Collapse or resize the sidebars. Open outline/backlinks and try the nested checklist, Unicode note and long reading fixture.
- Press **Ctrl+F** in a note to highlight matches. Use **Enter** or **Shift+Enter** to move between them, **Aa** to match case and **Esc** to return to the note.
- Press **Ctrl+Shift+F** and search for `check` to see highlighted snippets grouped by note. Click a snippet to jump to that occurrence. Try searching for text you just typed before saving.
- Press **Ctrl+P** for commands or **Ctrl+K** for notes. In the quick switcher, **Ctrl+Enter** opens a new tab, **Ctrl+Alt+Enter** opens to the right and **Shift+Enter** starts creating a note.
- Type `[[` in Source or Live Preview for link suggestions. Use **↑/↓** to select, **Enter** to insert and **Esc** to dismiss. Try `[[Workspace demo/01-Workspace tour#` for heading suggestions. Use `#^` for a block with an explicit ID and `|` for a custom label. Follow links in Source with **Ctrl+click**.
- Open the paperclip panel for attachment progress. **Tools > Attachments...** retains the detailed legacy dialog. **Tools > Add Attachment...** imports a file and inserts its link into the active note.
- Drop local image files into Source or Live Preview, or paste copied files or clipboard pixels with **Ctrl+V**. Images become separate centered blocks. Supported file types are PNG, JPEG, GIF, WebP and BMP, within the preview limits of 16 MiB encoded and 16 megapixels. Clipboard pixels are stored as PNG. Several files retain their order, and existing assets are preserved under distinct names.
- Click an image in Live Preview to show eight resize handles. Drag a corner to change both dimensions independently or an edge to change its axis. Hold **Shift** while dragging a corner or edge to preserve the aspect ratio (corner drags keep the opposite corner anchored; edge drags scale both dimensions while keeping the opposite edge's midpoint anchored), and toggle **Shift** during a drag without jumping. **Esc** cancels, and a completed drag takes one **Undo**. The note stores each occurrence's dimensions as `![alt|320x180](assets/photo.png)` or `![[photo.png|320x180]]`; the attachment bytes remain intact.
- With an image selected, **Ctrl+C** copies its pixels and Markdown reference. Pasting in the same vault reuses the attachment; pasting in another vault imports the pixels. The requested dimensions survive both paths. Check Save/reopen and compare the same occurrence on CLIENT-B, including an image whose attachment arrives after its note.
- Close and reopen the windows normally. Tabs, groups, view modes and positions should restore. Save test edits before forcibly stopping demo processes.

Check both wide and narrow windows. Focus should remain visible when navigating by keyboard. The PNG, CSV and binary files exercise attachment entries without opening binary bytes as Markdown.

## Try Autosave and note history

1. Edit a note and wait two seconds after typing. Autosave writes its Markdown and creates a history entry for the changed bytes. Use **File > Autosave** to change the setting for this vault.
2. Edit again and press **Ctrl+S**. Open **Note History…** from the note menu to see both versions. Selecting a version opens a read-only preview.
3. Choose **Restore Version…** and confirm. The current text is kept as a return point. Use **Undo** in the editor to reverse the restore.
4. Try a save while the demo server is offline. The version is available locally and uploads after reconnecting.

See [server compaction rollout](../server/COMPACTION.md) for testing snapshot recovery and enabling journal pruning on an updated server.

## Interrupt and resume a real attachment

1. Let the initial transfers finish. Run `check` until it prints `All attachment hashes match`.
2. Enable slow transfer and import `/tmp/DEMO/to-import/workspace-upload-3MiB-plus-17.bin` through **Tools > Add Attachment...** in CLIENT-A. Save the note and press **F5** in both windows.
3. While a non-final byte offset is visible, stop the backend:

   ```sh
   python3 tools/workspace_demo.py slow /tmp/DEMO
   python3 tools/workspace_demo.py offline /tmp/DEMO
   ```

   Run `slow` before importing. Use `to-import/import-me-18MiB.bin` instead if you need more time to interrupt. The windows and proxy stay running. Expect a visible connection error or retry; local files and unsaved note content must remain intact.

4. Restore the same server state, press **F5** in both windows, then remove artificial delay:

   ```sh
   python3 tools/workspace_demo.py resume /tmp/DEMO
   python3 tools/workspace_demo.py fast /tmp/DEMO
   python3 tools/workspace_demo.py check /tmp/DEMO
   ```

   Transfers must finish without hash conflicts or truncated final files. `check` compares every regular attachment below CLIENT-A/assets with CLIENT-B using SHA-256. Exit code 0 means all match; exit code 1 lists pending or conflicting paths. Repeat while transfers are still active.

The preloaded `chunk-boundary-1MiB-plus-37.bin` covers a full 1 MiB chunk followed by a 37-byte tail. The import fixture covers three full chunks and a 17-byte tail. PNG, PDF, CSV, ZIP, WAV and empty binary examples remain available from the original attachment demo.

**Cancel Transfer** intentionally persists cancellation. It does not simulate a network interruption. Use a fresh filename/import for another upload after cancellation. Published attachments are immutable: modifying an already published path should show a conflict and preserve independent local bytes.

## Reopen and stop

```sh
python3 tools/workspace_demo.py open /tmp/DEMO
python3 tools/workspace_demo.py stop /tmp/DEMO
```

`open` reuses live processes and starts missing ones. `stop` targets only this demo's recorded process identities. Save edits first; stopping the client process does not replace the normal dirty-note close workflow. Logs remain in the demo root.
