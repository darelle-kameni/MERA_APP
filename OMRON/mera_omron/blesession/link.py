from __future__ import annotations

from dataclasses import dataclass


@dataclass
class LinkInfo:
    via: str | None = None
    source: str | None = None
    proxy: str | None = None


def connected_via(client):
    return None
