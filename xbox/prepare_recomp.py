#!/usr/bin/env python3
"""Select stub or privately supplied PPU sources. Never print secret URLs.

Inputs are environment variables, not command-line arguments (URLs can contain
credentials). Private inputs live under RUNNER_TEMP, never the package tree.
"""
import os
import json
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request
import zipfile

MAX_DOWNLOAD = 2 * 1024**3
MAX_EXTRACT = 8 * 1024**3


def safe_name(name):
    path = PurePosixPath(name.replace('\\', '/'))
    reserved = {'CON', 'PRN', 'AUX', 'NUL', *(f'COM{i}' for i in range(1, 10)), *(f'LPT{i}' for i in range(1, 10))}
    if (path.is_absolute() or '..' in path.parts or any(ord(c) < 32 or c in ':<>"|?*' for c in name)
            or any(part.rstrip(' .').split('.')[0].upper() in reserved or part.endswith((' ', '.')) for part in path.parts)):
        raise ValueError('Unsafe archive member path')
    return path


def unpack(archive, output):
    """No links/devices, no traversal, bounded expanded size and file count."""
    output.mkdir(parents=True, exist_ok=True)
    total = 0
    count = 0

    def destination(name, size):
        nonlocal total, count
        total += size
        count += 1
        if total > MAX_EXTRACT or count > 50000:
            raise ValueError('Archive exceeds extraction limits')
        return output.joinpath(*safe_name(name).parts)

    if zipfile.is_zipfile(archive):
        with zipfile.ZipFile(archive) as data:
            for item in data.infolist():
                if (item.external_attr >> 16) & 0o170000 == 0o120000:
                    raise ValueError('Archive links are forbidden')
                dest = destination(item.filename, item.file_size)
                if item.is_dir():
                    dest.mkdir(parents=True, exist_ok=True)
                else:
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    with data.open(item) as src, dest.open('wb') as dst:
                        shutil.copyfileobj(src, dst)
    else:
        with tarfile.open(archive) as data:
            for item in data:
                dest = destination(item.name, item.size)
                if item.isdir():
                    dest.mkdir(parents=True, exist_ok=True)
                elif item.isfile():
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    with data.extractfile(item) as src, dest.open('wb') as dst:
                        shutil.copyfileobj(src, dst)
                else:
                    raise ValueError('Only regular files/directories are allowed')


def download(url, dest):
    if not url.startswith('https://'):
        raise ValueError('Private input must use HTTPS')
    # No URL, HTTP response body or exception detail in the public build log.
    with urllib.request.urlopen(url, timeout=120) as response, dest.open('wb') as out:
        if not response.geturl().startswith('https://'):
            raise ValueError('HTTPS downgrade forbidden')
        total = 0
        while chunk := response.read(1024 * 1024):
            total += len(chunk)
            if total > MAX_DOWNLOAD:
                raise ValueError('Private input exceeds download limit')
            out.write(chunk)


def validate_sources(root):
    candidates = list(root.rglob('ppu_recomp.h'))
    valid = []
    for header in candidates:
        sources = list(header.parent.glob('*.c')) + list(header.parent.glob('*.cpp'))
        # The real lifter emits a literal table count, not a placeholder table.
        if any(re.search(r'\bfunction_table_count\s*=\s*[1-9][0-9]*\s*;',
                         source.read_text(encoding='utf-8', errors='replace')) for source in sources):
            valid.append(header.parent)
    if len(valid) != 1:
        raise ValueError('Expected exactly one nonempty lifted PPU directory')
    return valid[0]


def main():
    repo = Path(__file__).resolve().parents[1]
    mode = os.environ.get('RECOMP_MODE', 'auto') or 'auto'
    if mode not in ('auto', 'stub', 'full'):
        raise ValueError('Invalid recomp mode')
    archive_url = os.environ.get('RECOMP_ARCHIVE_URL', '')
    eboot_url = os.environ.get('RECOMP_EBOOT_URL', '')
    # Untrusted PR runs always use public sources, even same-repo PRs.
    trusted = os.environ.get('GITHUB_EVENT_NAME') in ('push', 'workflow_dispatch')
    private = trusted and mode != 'stub' and bool(archive_url or eboot_url)
    if mode == 'full' and not private:
        raise ValueError('Full mode requires a private input secret on a trusted event')
    selected = repo / 'xbox/ci_stub_recomp'
    if private:
        work = Path(os.environ['RUNNER_TEMP']) / 'ds-private-recomp'
        work.mkdir(parents=True, exist_ok=False)
        output = work / 'sources'
        payload = work / 'input'
        try:
            download(archive_url or eboot_url, payload)
            if archive_url:
                unpack(payload, output)
            else:
                header = payload.open('rb')
                with header:
                    h = header.read(20)
                if len(h) != 20 or h[:6] != b'\x7fELF\x02\x02' or h[18:20] != b'\x00\x15':
                    raise ValueError('EBOOT must be decrypted ELF64 BE PPC64')
                # Both analysis and lifting may contain guest strings: private log only.
                analysis = work / 'analysis'
                tools = repo / 'ps3recomp/tools'
                with (work / 'lifter-private.log').open('wb') as log:
                    subprocess.run([sys.executable, str(tools / 'ppu_loader.py'),
                                    str(payload), '--output', str(analysis)],
                                   check=True, stdout=log, stderr=subprocess.STDOUT)
                    functions = analysis / 'input.functions.json'
                    if not json.loads(functions.read_text()):
                        raise ValueError('No OPD function analysis; supply a validated lifted archive instead')
                    subprocess.run([sys.executable, str(tools / 'ppu_lifter.py'),
                                    str(payload), '--functions', str(functions),
                                    '--hle-stubs', str(analysis / 'input.imports.json'),
                                    '--output', str(output), '--jobs', '2'],
                                   check=True, stdout=log, stderr=subprocess.STDOUT)
            selected = validate_sources(output)
        finally:
            payload.unlink(missing_ok=True)
    with open(os.environ['GITHUB_ENV'], 'a', encoding='utf-8') as env:
        env.write(f'RECOMP_DIR={selected.as_posix()}\n')
        env.write(f'RECOMP_BUILD_KIND={"full" if private else "hardware-dry-run"}\n')
    if os.environ.get('GITHUB_OUTPUT'):
        with open(os.environ['GITHUB_OUTPUT'], 'a', encoding='utf-8') as out:
            out.write(f'kind={"full-static-ppu" if private else "hardware-dry-run"}\n')
    print('Selected: real lifted PPU sources' if private else 'Selected: public hardware dry-run stub')


if __name__ == '__main__':
    try:
        main()
    except Exception:
        print('::error::Recomp input preparation failed. Check secret, format and nonempty PPU output; private details suppressed.')
        sys.exit(1)
