# SPDX-License-Identifier: GPL-2.0-or-later
"""Building blocks shared by scenarios."""

# Lunar Lake shape: 2 P-cores, 4 E-cores, 2 LP E-cores.
LNL = "model=189 P=0-1 E=2-5 L=6-7"

# Class defaults that put every class on different CPUs under LNL, so a
# wrong class shows as a wrong mask. Applied to every <States> block.
DISTINCT_CLASSES = {
    "UserInteractive": "ActivePcores",
    "UserInitiated": "ActiveEcores",
    "Utility": "ActiveEcores, ActiveLcores",
    "Background": "ActiveLcores",
}


def placement(**extra):
    """A PLATFORM with per-process placement on and DISTINCT_CLASSES."""
    p = {
        "topology": LNL,
        "config": {"UseProcessCPUSet": 1},
        "class_defaults": dict(DISTINCT_CLASSES),
    }
    for k, v in extra.items():
        if isinstance(v, dict) and isinstance(p.get(k), dict):
            p[k] = {**p[k], **v}
        else:
            p[k] = v
    return p
