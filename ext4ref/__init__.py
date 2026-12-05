"""ext4ref — engine referensi ext4 (read-only) untuk proyek ext4win."""

from __future__ import annotations

from .fs import Ext4Error, Ext4FS, NotFound, NotSupported, VolumeInfo
from .errors import AlreadyExists, NoSpace
from .inode import Inode
from .superblock import Superblock

__version__ = "0.2.0"

__all__ = [
    "Ext4FS",
    "Ext4Error",
    "AlreadyExists",
    "NoSpace",
    "NotFound",
    "NotSupported",
    "VolumeInfo",
    "Inode",
    "Superblock",
    "__version__",
]
