#!/usr/bin/env python3
"""Publish only fixed-category counts from a private compiler log.

Never emit paths, source, symbols, messages, or other data from the input.
The runner retains the raw log only locally; annotations carry numeric counts.
"""
import re
import sys

# Fixed labels and patterns: no matched text is ever included in output.
CATEGORIES = (
    ('failed_commands', re.compile(r'^FAILED:', re.I)),
    ('compiler_errors', re.compile(r'\b(?:fatal\s+)?error(?:\s+C\d+)?\s*:', re.I)),
    ('linker_errors', re.compile(r'\b(?:LNK\d+|undefined (?:reference|symbol)|unresolved external)', re.I)),
    ('memory_exhaustion', re.compile(r'out of memory|not enough memory|memory exhausted|cannot allocate memory|C1060|C1076', re.I)),
    ('missing_files', re.compile(r'no such file or directory|file not found|cannot open (?:include|input) file|C1083', re.I)),
    ('undeclared_identifier', re.compile(r'error:.*(?:undeclared identifier|was not declared|not declared in this scope)', re.I)),
    ('unknown_type', re.compile(r'error:.*(?:unknown type name|does not name a type|unknown type)', re.I)),
    ('syntax_error', re.compile(r'error:.*(?:expected [\x27\x60\x22]|expected expression|expected a declaration)', re.I)),
    ('type_mismatch', re.compile(r'error:.*(?:cannot convert|incompatible (?:type|pointer)|invalid operands|no matching function)', re.I)),
    ('compiler_crash', re.compile(r'internal compiler error|PLEASE submit a bug report|segmentation fault|access violation', re.I)),
    ('ninja_stopped', re.compile(r'^ninja: build stopped:', re.I)),
)


def summarize(path):
    counts = {name: 0 for name, _ in CATEGORIES}
    with open(path, encoding='utf-8', errors='replace') as log:
        for line in log:
            for name, pattern in CATEGORIES:
                if pattern.search(line):
                    counts[name] += 1
    return counts


def main():
    try:
        counts = summarize(sys.argv[1])
    except (IndexError, OSError):
        print('::notice::Private build summary unavailable; no log content published.')
        return
    fields = ' '.join(f'{name}={value}' for name, value in counts.items())
    print('::notice::Private build summary (counts only): ' + fields)


if __name__ == '__main__':
    main()
