#!/usr/bin/env python3
"""A module's pipelines.bin: the render states its game draws, merged from the lists the GE's renderer records on a device
(<data root>/.cache/nakagawa-recomp/gegpu/gegpu-keys-v1.bin). The renderer compiles every state in it before the game starts.

    python3 -I sdk/tools/pipeline_list.py OUT IN [IN ...]   (OUT may be among the INs: it is read first)
    python3 -I sdk/tools/pipeline_list.py --count FILE

Each key once, in the order first seen. Every file must be a list of the same version and key size, or nothing is written."""
import os
import struct
import sys

HEAD = struct.Struct("<4sIII")


def read(path):
    data = open(path, "rb").read()
    if len(data) < HEAD.size:
        sys.exit(f"pipeline_list: {path}: too short")
    magic, version, key_size, count = HEAD.unpack_from(data)
    if magic != b"GEPK":
        sys.exit(f"pipeline_list: {path}: not a pipeline list")
    if len(data) != HEAD.size + count * key_size:
        sys.exit(f"pipeline_list: {path}: its size does not match its count")
    keys = [data[HEAD.size + i * key_size:HEAD.size + (i + 1) * key_size] for i in range(count)]
    return version, key_size, keys


def main():
    args = sys.argv[1:]
    if len(args) == 2 and args[0] == "--count":
        version, key_size, keys = read(args[1])
        print(f"{args[1]}: {len(keys)} states (version {version}, {key_size} bytes a key)")
        return
    if len(args) < 2:
        sys.exit(__doc__)
    out, ins = args[0], args[1:]
    if os.path.exists(out) and out not in ins:
        ins = [out] + ins
    form, keys, seen = None, [], set()
    for path in ins:
        version, key_size, these = read(path)
        if form is None:
            form = (version, key_size)
        elif form != (version, key_size):
            sys.exit(f"pipeline_list: {path}: version {version}, {key_size}-byte keys, not {form[0]}, {form[1]}: nothing written")
        added = 0
        for k in these:
            if k not in seen:
                seen.add(k)
                keys.append(k)
                added += 1
        print(f"{path}: {len(these)} states, {added} new")
    tmp = out + ".part"
    with open(tmp, "wb") as f:
        f.write(HEAD.pack(b"GEPK", form[0], form[1], len(keys)))
        f.write(b"".join(keys))
    os.replace(tmp, out)
    print(f"{out}: {len(keys)} states")


if __name__ == "__main__":
    main()
