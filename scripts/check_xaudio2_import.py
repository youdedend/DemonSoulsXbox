#!/usr/bin/env python3
"""Prove a direct SDK XAudio2 call using COFF symbols AND the final PE imports.

SDK import libraries may bind by ordinal, so requiring a named function in
`dumpbin /imports` alone rejects valid SDK-linked binaries. A direct undefined
__imp_XAudio2Create in the actual audio object plus XAUDIO2_9.dll in the final
PE is required; neither a link command nor a string constant is evidence.
"""
import argparse
from pathlib import Path
import re


def verify(symbols, imports):
    direct = re.search(r"^.*\bUNDEF\b[^\r\n]*\|\s*(__imp_XAudio2Create(?:WithVersionInfo)?)\s*$",
                       symbols, re.MULTILINE | re.IGNORECASE)
    if not direct:
        raise ValueError("Missing direct SDK XAudio2Create import reference in cellAudio.c.obj")
    if not re.search(r"^\s*(?:DLL Name:\s*)?xaudio2_9\.dll\s*$", imports,
                     re.MULTILINE | re.IGNORECASE):
        raise ValueError("Missing SDK XAUDIO2_9.dll import in the final PE")
    named = bool(re.search(r"\bXAudio2Create(?:WithVersionInfo)?\b", imports))
    return f"{direct.group(1)} (COFF UNDEF) + XAUDIO2_9.dll (PE, {'named' if named else 'ordinal'} import)"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--symbols", required=True, type=Path)
    parser.add_argument("--imports", required=True, type=Path)
    args = parser.parse_args()
    try:
        evidence = verify(args.symbols.read_text(encoding="utf-8-sig", errors="replace"),
                          args.imports.read_text(encoding="utf-8-sig", errors="replace"))
    except ValueError as error:
        parser.exit(1, f"XAudio2 direct SDK import audit FAILED: {error}\n")
    print(f"Direct SDK XAudio2Create import: PASS: {evidence}")


if __name__ == "__main__":
    main()
