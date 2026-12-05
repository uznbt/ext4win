"""Exception yang dipakai engine ext4."""

from __future__ import annotations


class Ext4Error(Exception):
    """Kesalahan struktur filesystem atau operasi."""


class NotFound(Ext4Error):
    pass


class AlreadyExists(Ext4Error):
    pass


class NotSupported(Ext4Error):
    pass


class NoSpace(Ext4Error):
    pass
