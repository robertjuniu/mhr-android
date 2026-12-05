"""Synchronize the verified Rise compaction module, including existing private DMSV bundles."""

import argparse
import hashlib
from pathlib import Path
import shutil
import struct

import dmsv


KEY = 0xEEEB02284C2A5054
ORIGINAL_SHA256 = "0418a3eb1604eeeda9f1ed5ad054aea798d8fb11e07976575caa7ecab363a085"


def patch_shader(spv):
    # shortcut: exact module only; move synchronization into the translator after validating other control-flow shapes.
    if hashlib.sha256(spv).hexdigest() != ORIGINAL_SHA256:
        raise ValueError("Unrecognized Rise compaction module. Revalidate its control flow before patching.")

    words = struct.unpack(f"<{len(spv) // 4}I", spv)
    out = list(words[:5])
    scope, semantics, lane_float, lane, base, done, lane_zero, init, init_end, tail_float, tail_lane = range(words[3], words[3] + 11)
    out[3] += 11

    def emit(opcode, *operands):
        out.extend(((len(operands) + 1) << 16 | opcode, *operands))

    i = 5
    constants_added = False
    moved_boundaries = 0
    while i < len(words):
        length, opcode = words[i] >> 16, words[i] & 0xffff
        inst = words[i + 1:i + length]
        if opcode == 43 and not constants_added and inst[0] == 1:
            emit(43, 1, scope, 2)  # Workgroup scope
            emit(43, 1, semantics, 0x108)  # AcquireRelease | WorkgroupMemory
            constants_added = True
        if opcode == 65 and inst[1] == 389:
            # The three shared scalars need a single writer before the first barrier.
            emit(61, 4, lane_float, 61)
            emit(124, 6, lane, lane_float)
            emit(170, 75, lane_zero, lane, 331)
            emit(247, init_end, 0)
            emit(250, lane_zero, init, init_end)
            emit(248, init)
        if opcode == 61 and inst[1] == 395:
            emit(249, init_end)
            emit(248, init_end)
        if opcode == 247 and inst[0] == 960:
            # Invisible lanes mark breaks between index ranges. They must vote before the visible-only branch.
            emit(339, 47, 595, 593, 574)  # OpGroupNonUniformBallot
        if opcode == 339 and inst[1] in (595, 602, 609, 613):
            if inst[1] != 595:
                emit(83, 47, inst[1], 595)  # OpCopyObject, same ballot for each 32-lane word
            moved_boundaries += 1
        elif opcode == 62 and inst == (78, 1231):
            # Out-of-range lanes stay at the barriers until the workgroup finishes.
            emit(61, 4, tail_float, 61)
            emit(124, 1, tail_lane, tail_float)
            emit(130, 1, base, 1228, tail_lane)
            emit(174, 75, done, base, 1230)
            emit(62, 78, done)
        else:
            out.extend(words[i:i + length])
        if opcode == 248 and inst[0] in (534, 960, 1040, 1227):
            emit(224, scope, scope, semantics)
        i += length
    assert moved_boundaries == 4
    return struct.pack(f"<{len(out)}I", *out)


def patch_bundle(source, destination):
    with dmsv.Bundle(source) as bundle:
        match = next(((i, e) for i, e in enumerate(bundle.entries) if e[0] == KEY and e[1] == 5), None)
        if match is None:
            raise ValueError("Rise compaction module is missing from the DMSV bundle.")
        slot, entry = match
        patched = patch_shader(bundle.spv(entry))
        offset = len(bundle.m)
        replacement = (*entry[:2], offset, len(patched), *entry[4:6], 0)
        index = dmsv.HDR.size + dmsv.ENT.size * slot
        if offset + len(patched) >= 1 << 32:
            raise ValueError("Patched DMSV exceeds the bundle's 32-bit offset range.")
        with source.open("rb") as original, destination.open("xb") as output:
            shutil.copyfileobj(original, output)
            output.write(patched)
            output.seek(index)
            output.write(dmsv.ENT.pack(*replacement))
    with dmsv.Bundle(destination) as bundle:
        if bundle.spv(bundle.entries[slot]) != patched:
            raise ValueError("Patched DMSV entry failed readback.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    patch_bundle(args.source, args.destination)


if __name__ == "__main__":
    main()
