# SPDX-License-Identifier: GPL-2.0-only
"""Modular microcode transformation pass registry."""

from __future__ import annotations

from dataclasses import dataclass
from typing import Callable

from ..ir import Program


@dataclass(frozen=True)
class PassSpec:
    name: str
    phase: int
    description: str
    fn: Callable[[Program], None]
    default_enabled: bool = True


_REGISTRY: list[PassSpec] = []


def register_pass(
    name: str,
    *,
    phase: int,
    description: str,
    default_enabled: bool = True,
) -> Callable[[Callable[[Program], None]], Callable[[Program], None]]:
    def decorator(fn: Callable[[Program], None]) -> Callable[[Program], None]:
        if any(p.name == name for p in _REGISTRY):
            raise ValueError(f"duplicate pass name: {name}")
        _REGISTRY.append(
            PassSpec(
                name=name,
                phase=phase,
                description=description,
                fn=fn,
                default_enabled=default_enabled,
            )
        )
        return fn

    return decorator


def list_passes() -> list[PassSpec]:
    return list(_REGISTRY)


def resolve_passes(
    *,
    no_passes: bool = False,
    without: set[str] | None = None,
    enable: set[str] | None = None,
    only: list[str] | None = None,
) -> list[PassSpec]:
    """Resolve ordered pass list from CLI toggles."""
    if no_passes:
        return []
    known = {p.name: p for p in _REGISTRY}
    without = set(without or ())
    enable = set(enable or ())
    for name in without | enable | set(only or ()):
        if name not in known:
            raise ValueError(
                f"unknown pass {name!r}; known: {', '.join(known)}"
            )
    if only is not None:
        return [known[name] for name in only if name not in without]
    selected: list[PassSpec] = []
    for spec in _REGISTRY:
        if spec.name in without:
            continue
        if spec.default_enabled or spec.name in enable:
            selected.append(spec)
    return selected


# Import pass modules so they self-register in deterministic execution order.
from . import phase1 as _phase1  # noqa: E402, F401
from . import phase2 as _phase2  # noqa: E402, F401
from . import phase3 as _phase3  # noqa: E402, F401
from . import phase4 as _phase4  # noqa: E402, F401


@register_pass(
    "version_tag",
    phase=1,
    description=(
        "Stamp custom microcode version tag (0x20<phase>08.<deterministic-minor>) "
        "in trailer 0xaaaaaaaa so dmesg distinguishes custom builds from stock."
    ),
)
def _pass_version_tag(prog: Program) -> None:
    known = {p.name: p.phase for p in _REGISTRY}
    max_phase = max((known.get(name, 1) for name in prog.applied_passes), default=1)
    _phase1.stamp_version_tag(prog, max_phase)
