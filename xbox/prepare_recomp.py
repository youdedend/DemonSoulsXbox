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
STAGE = "selection"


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


def download_private_release(dest, work):
    """Fetch a fixed private release asset with the runner's GitHub token.

    Check visibility and size before downloading, and never put gh diagnostics
    or authorization data into the workflow log. No release URL is required.
    """
    repo = os.environ.get('GITHUB_REPOSITORY', '')
    if not re.fullmatch(r'[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+', repo):
        raise ValueError('Invalid repository')
    if not os.environ.get('GH_TOKEN'):
        raise ValueError('Missing workflow token')
    gh = shutil.which('gh') or 'gh'
    info = subprocess.run([gh, 'repo', 'view', repo, '--json', 'isPrivate'],
                          check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if json.loads(info.stdout).get('isPrivate') is not True:
        raise ValueError('Private release input requires a private repository')
    info = subprocess.run([gh, 'release', 'view', 'private-eboot', '--repo', repo,
                           '--json', 'isDraft,assets'],
                          check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    release = json.loads(info.stdout)
    assets = [item for item in release.get('assets', []) if item.get('name') == 'EBOOT.elf']
    if release.get('isDraft') is not False or len(assets) != 1:
        raise ValueError('Expected one published private EBOOT asset')
    size = assets[0].get('size')
    if type(size) is not int or not 0 < size <= MAX_DOWNLOAD:
        raise ValueError('Private input exceeds download limit or has invalid size')
    with (work / 'release-private.log').open('wb') as log:
        subprocess.run([gh, 'release', 'download', 'private-eboot', '--repo', repo,
                        '--pattern', 'EBOOT.elf', '--output', str(dest)],
                       check=True, stdout=log, stderr=subprocess.STDOUT)
    if dest.stat().st_size != size:
        raise ValueError('Downloaded input size mismatch')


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


def validate_spu(root):
    """Accept one complete SPU tree, reject ambiguous or partial trees."""
    registries = list(root.rglob('spu_workloads.c')) if root.exists() else []
    images = list(root.rglob('spu_recomp.c')) if root.exists() else []
    if not registries and not images:
        return None
    if len(registries) != 1:
        raise ValueError('Expected exactly one SPU registry')
    directory = registries[0].parent
    if not list(directory.glob('*/spu_recomp.c')) or any(
            image.parent.parent != directory for image in images):
        raise ValueError('Incomplete or ambiguous lifted SPU directory')
    return directory


def main():
    global STAGE
    repo = Path(__file__).resolve().parents[1]
    mode = os.environ.get('RECOMP_MODE', 'auto') or 'auto'
    if mode not in ('auto', 'stub', 'full'):
        raise ValueError('Invalid recomp mode')
    archive_url = os.environ.get('RECOMP_ARCHIVE_URL', '')
    eboot_url = os.environ.get('RECOMP_EBOOT_URL', '')
    release_input = (os.environ.get('RECOMP_PRIVATE_RELEASE', '') == '1' or
                     (mode == 'full' and os.environ.get('GITHUB_EVENT_NAME') == 'workflow_dispatch'
                      and not archive_url and not eboot_url))
    if release_input:
        archive_url = eboot_url = ''
    # Untrusted PR runs always use public sources, even same-repo PRs.
    trusted = os.environ.get('GITHUB_EVENT_NAME') in ('push', 'workflow_dispatch')
    private = trusted and mode != 'stub' and bool(archive_url or eboot_url or release_input)
    if mode == 'full' and not private:
        raise ValueError('Full mode requires a private input secret on a trusted event')
    selected = repo / 'xbox/ci_stub_recomp'
    spu = None
    if private:
        work = Path(os.environ['RUNNER_TEMP']) / 'ds-private-recomp'
        work.mkdir(parents=True, exist_ok=False)
        output = work / 'sources'
        payload = work / 'input'
        try:
            STAGE = "private input download"
            if release_input:
                download_private_release(payload, work)
            else:
                download(archive_url or eboot_url, payload)
            STAGE = "input validation"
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
                    STAGE = 'PPU analysis'
                    subprocess.run([sys.executable, str(tools / 'ppu_loader.py'),
                                    str(payload), '--output', str(analysis)],
                                   check=True, stdout=log, stderr=subprocess.STDOUT)
                    functions = analysis / 'input.functions.json'
                    if not json.loads(functions.read_text()):
                        raise ValueError('No OPD function analysis; supply a validated lifted archive instead')
                    STAGE = 'PPU lifting'
                    subprocess.run([sys.executable, str(tools / 'ppu_lifter.py'),
                                    str(payload), '--functions', str(functions),
                                    '--hle-stubs', str(analysis / 'input.imports.json'),
                                    '--output', str(output), '--jobs', '2'],
                                   check=True, stdout=log, stderr=subprocess.STDOUT)
                    spu_output = work / 'spu'
                    STAGE = 'SPU discovery and lifting'
                    subprocess.run([sys.executable, str(tools / 'build_spu_workloads.py'),
                                    '--input', str(payload), '--lifted', str(spu_output),
                                    '--out', str(spu_output / 'spu_workloads.c'),
                                    '--constructor', '--merge-chunks'],
                                   check=True, stdout=log, stderr=subprocess.STDOUT)
            STAGE = "generated source validation"
            selected = validate_sources(output)
            if not archive_url:
                inventory = json.loads((work / 'spu/inventory.json').read_text())
                if not inventory.get('complete'):
                    raise ValueError('Incomplete SPU inventory')
                if not inventory.get('programs'):
                    (work / 'spu/spu_workloads.c').unlink(missing_ok=True)
            spu = validate_spu(output if archive_url else work / 'spu')
        finally:
            payload.unlink(missing_ok=True)
    kind = ('full-static-ppu-spu' if spu else 'full-static-ppu') if private else 'hardware-dry-run'
    variables = {'RECOMP_DIR': selected.as_posix(),
                 'SPU_DIR': (spu or repo / 'project/spu').as_posix(),
                 'PORT_ENABLE_SPU': 'ON' if spu else 'OFF',
                 'RECOMP_BUILD_KIND': kind}
    with open(os.environ['GITHUB_ENV'], 'a', encoding='utf-8') as env:
        for key, value in variables.items():
            env.write(f'{key}={value}\n')
    if os.environ.get('GITHUB_OUTPUT'):
        with open(os.environ['GITHUB_OUTPUT'], 'a', encoding='utf-8') as out:
            for key, value in variables.items():
                out.write(f'{key}={value}\n')
            out.write(f'kind={kind}\n')
    print('Selected: ' + kind)


if __name__ == '__main__':
    try:
        main()
    except Exception:
        print(f'::error::Recomp input preparation failed at {STAGE}; private details suppressed.')
        sys.exit(1)
