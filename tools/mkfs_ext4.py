"""CLI pembuat image ext4 untuk test.

Contoh:
    python tools/mkfs_ext4.py out.img --file hello.txt=Hello
    python tools/mkfs_ext4.py out.img --tree tests/sample_tree.json
"""

from __future__ import annotations

import argparse
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ext4ref.mkfs import build_image  # noqa: E402


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Buat image ext4 kecil untuk test")
    parser.add_argument("image")
    parser.add_argument("--file", action="append", default=[], metavar="PATH=ISI")
    parser.add_argument("--tree", help="file JSON berisi struktur direktori")
    parser.add_argument("--block-size", type=int, default=1024)
    parser.add_argument("--inode-size", type=int, default=256)
    parser.add_argument("--inodes", type=int, default=64)
    parser.add_argument("--metadata-csum", action="store_true")
    parser.add_argument("--no-fragment", action="store_true")
    args = parser.parse_args(argv)

    tree: dict = {}
    if args.tree:
        with open(args.tree, "r", encoding="utf-8") as f:
            raw = json.load(f)
        tree = _from_json(raw)

    for item in args.file:
        if "=" not in item:
            parser.error(f"--file harus PATH=ISI: {item!r}")
        path, content = item.split("=", 1)
        _insert(tree, path.strip("/").split("/"), content.encode())

    if not tree:
        tree = {"hello.txt": b"Hello, ext4!\n"}

    build_image(
        args.image,
        tree,
        block_size=args.block_size,
        inode_size=args.inode_size,
        inodes=args.inodes,
        metadata_csum=args.metadata_csum,
        fragment=not args.no_fragment,
    )
    print(f"image dibuat: {args.image}")
    return 0


def _insert(tree: dict, parts: list[str], data: bytes) -> None:
    if len(parts) == 1:
        tree[parts[0]] = data
        return
    node = tree.setdefault(parts[0], {})
    if not isinstance(node, dict):
        raise SystemExit(f"path bentrok: {parts[0]} sudah berupa file")
    _insert(node, parts[1:], data)


def _from_json(node) -> dict:
    if isinstance(node, dict):
        return {k: _from_json(v) for k, v in node.items()}
    if isinstance(node, str):
        return node.encode()
    raise SystemExit(f"nilai JSON tidak didukung: {type(node)!r}")


if __name__ == "__main__":
    raise SystemExit(main())
