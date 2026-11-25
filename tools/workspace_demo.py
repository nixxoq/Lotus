#!/usr/bin/env python3
"""Populate and run the redesigned workspace using the existing attachment demo."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile

import attachment_demo as attachments


def write_fixture(base, relative, content):
    """Publish a complete fixture without replacing an existing user file."""
    destination = base / relative
    parent = base
    for part in Path(relative).parts[:-1]:
        parent = parent / part
        if parent.is_symlink():
            raise RuntimeError(f"Refusing fixture directory symlink: {parent}")
        parent.mkdir(mode=0o700, exist_ok=True)
    if destination.exists() or destination.is_symlink():
        return False
    descriptor, temporary = tempfile.mkstemp(prefix=".workspace-demo-", dir=parent)
    try:
        with os.fdopen(descriptor, "wb") as output:
            output.write(content.encode("utf-8") if isinstance(content, str) else content)
            output.flush()
            os.fsync(output.fileno())
        try:
            os.link(temporary, destination)
        except FileExistsError:
            return False
    finally:
        os.unlink(temporary)
    return True


def populate(root):
    vault = root / "CLIENT-A"
    if vault.is_symlink() or not vault.is_dir():
        raise RuntimeError("CLIENT-A must be a real demo directory")
    files = {
        "Workspace demo/01-Workspace tour.md": """---
title: A calmer place to think
tags: [workspace, manual-test]
---
# A calmer place to think

Use this populated vault to try tabs, Reading, split groups and attachment sync.
The second window receives the same notes through the real local server.

## Start with the workspace

1. Single-click a note in the file sidebar: it opens a temporary preview tab.
2. Double-click its tab to pin it. Typing also pins the tab.
3. Switch **Source** / **Reading** using the header buttons.
4. Open **View > Workspace > Split right** or **Split down**.
5. Put this note in Source in one group and Reading in another. Edit a line.

[[Workspace demo/Projects/Launch checklist|Launch checklist]] and
[[Workspace demo/Заметки/Идеи 😀|Unicode ideas]] link back here.
Open the outline/backlinks sidebar to inspect both sections and references.

## A small plan

| Area | What to try | Expected result |
| --- | --- | --- |
| Tabs | Edit, switch away, return | Unsaved text remains |
| Groups | Show one note twice | Content updates; cursors stay independent |
| Reading | Follow the links below | Correct note opens |
| Attachments | Paperclip, F5 | Offsets and results stay visible |

> Quiet chrome, readable text and visible focus matter more than decoration.

```cpp
QString greeting = QStringLiteral("Привет, workspace 😀");
// Keep source text intact when switching to Reading.
```

## Image and attachments

![Workspace palette](../assets/workspace/palette.png)

- [A binary crossing one chunk boundary](../assets/workspace/chunk-boundary-1MiB-plus-37.bin)
- [CSV with Unicode](../assets/workspace/данные.csv)
- [Existing large resumable transfer](../assets/large-24MiB.bin)

Import `to-import/workspace-upload-3MiB-plus-17.bin` with **Tools > Add Attachment...**.
Save with Ctrl+S. Press F5 in both windows. The paperclip opens transfer status.
The demo's root README and `docs/workspace_demo.md` contain offline/resume commands.
""",
        "Workspace demo/Projects/Launch checklist.md": """# Launch checklist

Back to [[Workspace demo/01-Workspace tour|Workspace tour]].
See also [[Workspace demo/Заметки/Идеи 😀|Unicode ideas]].

## Before a session

- [ ] Open two tabs and type different text into each.
- [ ] Return to the first tab without saving.
- [ ] Open the same note in another group.
- [ ] Confirm undo affects the shared note only once.

## During synchronization

Keep a dirty note in an inactive tab while pressing F5.
Check attachment progress while switching tabs and groups.

## Before closing

Try Ctrl+W on a dirty note's last view. Cancel must retain its content.
Save your test edits before using the demo stop command.
""",
        "Workspace demo/Заметки/Идеи 😀.md": """# Идеи 😀

Обратно: [[Workspace demo/01-Workspace tour|Workspace tour]].
Проверка Unicode: **Київ**, Ελληνικά, 日本語, café, 👩🏽‍💻.

## Независимые курсоры

Открой эту заметку в двух группах. Поставь курсоры в разные строки.
Печатай в одной группе: текст общий, положение второго курсора остаётся своим.

## Ссылки и поиск

Ищи `workspace-lighthouse-42` через Ctrl+Shift+F.
У [[Workspace demo/Projects/Launch checklist|чеклиста]] есть обратная ссылка.

```text
workspace-lighthouse-42
combining: é
emoji: 😀 🧪
```
""",
        "Workspace demo/Reference/Long reading.md": "# Long reading\n\n"
        + "\n\n".join(
            f"## Section {number:02d}\n\n"
            "Readable lines should stay comfortable in a wide window. "
            "Resize the group, collapse the sidebar, and switch between Source and Reading. "
            "Keep this view scrolled here while opening the same note in another group.\n\n"
            "[[Workspace demo/01-Workspace tour|Return to the workspace tour]]."
            for number in range(1, 19)
        ) + "\n",
        "Workspace demo/Reference/English vocabulary.md": """## Vocabulary

| Word | Meaning |
| --- | --- |
| spine | The line of bones down the center of the back that supports the body. |
| improve literacy rates | Help **more people** learn to read and write. |
| box-office success | A film that sells many tickets. |
| a\\|b | A literal pipe in one cell. |
| | |
## Phrases
| Phrase | Meaning |
| --- | --- |
| larger than life | Particularly *striking* or memorable. |
| out of the blue | Unexpectedly, without warning. |
""",
        "assets/workspace/palette.png": attachments.png(800, 280),
        "assets/workspace/chunk-boundary-1MiB-plus-37.bin": bytes(range(256)) * 4096 + bytes(range(37)),
        "assets/workspace/данные.csv": "id,city,note\n1,Київ,Unicode 😀\n2,日本語,workspace\n",
    }
    created = sum(write_fixture(vault, name, content) for name, content in files.items())
    upload = bytes(range(256)) * 12288 + bytes(range(17))
    write_fixture(root, "to-import/workspace-upload-3MiB-plus-17.bin", upload)
    manifest = [{"path": name, "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
                for name, content in files.items()
                for data in [content.encode("utf-8") if isinstance(content, str) else content]]
    write_fixture(root, "workspace-fixtures.json", json.dumps(manifest, ensure_ascii=False, indent=2) + "\n")
    print(f"Workspace fixtures added: {created}; existing files preserved")


def require_demo(root):
    for relative in ("private/settings.json", "private/session.json"):
        if not (root / relative).is_file():
            raise RuntimeError(f"Not an attachment demo: missing {relative}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["create", "populate", "open", "check", "offline", "resume", "fast", "slow", "stop"])
    parser.add_argument("root", nargs="?")
    parser.add_argument("--no-open", action="store_true", help="create fixtures and server without opening Qt windows")
    parser.add_argument("--live", action="store_true", help="use two accounts and direct Live Share connections")
    args = parser.parse_args()
    if args.no_open and args.action != "create":
        parser.error("--no-open applies only to create")
    if args.live and args.action != "create":
        parser.error("--live applies only to create")
    if args.action == "create":
        if not attachments.SERVER.is_file() or not attachments.CLIENT.is_file():
            raise RuntimeError("Build first: cmake --build build --target attachment_demo test_real_sync -j 2")
        root = Path(args.root).expanduser().resolve() if args.root else Path(tempfile.mkdtemp(prefix="localfirstkb-workspace-"))
        if not args.root:
            root.rmdir()
        if root.exists():
            raise RuntimeError("Demo root already exists; use populate or open to reuse it")
        try:
            attachments.prepare(root, live=args.live)
            populate(root)
            if not args.no_open:
                attachments.open_windows(root)
        except Exception:
            attachments.stop_demo(root)
            raise
        print("DEMO_ROOT=" + str(root))
        return 0
    if not args.root:
        parser.error("root is required")
    root = Path(args.root).expanduser().resolve()
    require_demo(root)
    if args.action == "populate":
        populate(root)
    elif args.action == "open":
        attachments.open_windows(root)
    elif args.action == "check":
        return attachments.check(root)
    elif args.action == "offline":
        attachments.stop_process(root, "server")
    elif args.action == "resume":
        attachments.start_server(root)
    elif args.action in ("fast", "slow"):
        if attachments.settings(root).get("live"):
            raise RuntimeError("Live Share uses a direct connection without attachment throttling")
        if args.action == "slow":
            (root / "slow-transfer").touch()
        else:
            (root / "slow-transfer").unlink(missing_ok=True)
    elif args.action == "stop":
        attachments.stop_demo(root)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError, ValueError) as error:
        print(f"Workspace demo: {error}", file=sys.stderr)
        raise SystemExit(1)
