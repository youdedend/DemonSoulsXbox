#!/usr/bin/env python3
"""Select stub or privately supplied PPU sources. Never print secret URLs.

Inputs are environment variables, not command-line arguments (URLs can contain
credentials). Private inputs live under RUNNER_TEMP, never the package tree.
"""
import os
import json
import hashlib
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request
import zipfile

MAX_DOWNLOAD = 2 * 1024**3
MAX_EXTRACT = 8 * 1024**3
STAGE = "selection"

# Exact public PC-port identities and offsets, from timboat/demons-souls-recomp
# setup/region.py at 50e2e9afcb0e0219146a7e19fd2d0c149b75bd45.
# Never apply a regional offset to an ELF that does not match byte-for-byte.
PC_REGIONS = {
    '90eaa5e9e48b4874292badc311ccea253e6a622ff188bfbdbe76e6f6821269d8':
        (0x16bb5e4, [(0x176b480, 384, 'B1463A6F2DF960AC'), (0x176b600, 2064, 'BD46853E5ADE5098')]),
    'ad67e0b852faa2b459a2344f80dbae21ce3c92263ebea67c643231c653e30ed3':
        (0x16bd05c, [(0x176d580, 384, 'B1463A6F2DF960AC'), (0x176d700, 2064, 'BD46853E5ADE5098')]),
    '9307f0c5b8e2079bfd9ae49a7f67ad95bebcc489f0326e663cb37d0bde6e4b43':
        (0x16f4534, [(0x17a5d00, 384, 'B1463A6F2DF960AC'), (0x17a5e80, 2064, 'DE217DB1989C21EA')]),
    '20ccff53aeb79d1ebc81e8cd9d42f6d23984619d4319702eb132437126ae2dc7':
        (0x16f0a8c, [(0x17a1a80, 384, 'B1463A6F2DF960AC'), (0x17a1c00, 2064, 'DE217DB1989C21EA')]),
    'f230f7d806b7f429e99eba80f3a323382e6515fcaf5a996d4bd0e72c8717be41':
        (0x16bca1c, [(0x176ca00, 384, 'B1463A6F2DF960AC'), (0x176cb80, 2064, 'BD46853E5ADE5098')]),
    'bb0f6b39b7e40d52de7ba95c8fedf82d81c3808906fc87b8e774234918f22146':
        (0x16bc9a4, [(0x176c980, 384, 'B1463A6F2DF960AC'), (0x176cb00, 2064, 'BD46853E5ADE5098')]),
}


def pc_recipe(payload):
    digest = hashlib.sha256()
    with payload.open('rb') as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(chunk)
    return PC_REGIONS.get(digest.hexdigest())


def write_raw_spu_jobs(payload, jobs, output):
    """Extract only reviewed, bounded jobs; verify every fingerprint first."""
    staged = []
    size = payload.stat().st_size
    with payload.open('rb') as source:
        for offset, length, expected in jobs:
            if offset < 0 or length <= 0 or length > 256 * 1024 or offset + length > size:
                raise ValueError('Reviewed SPURS job is outside input')
            source.seek(offset)
            raw = source.read(length)
            fp = 1469598103934665603
            for byte in raw:
                fp = ((fp ^ byte) * 1099511628211) & 0xffffffffffffffff
            if f'{fp:016X}' != expected:
                raise ValueError('Reviewed SPURS job fingerprint mismatch')
            staged.append((expected, raw))
    output.mkdir(parents=True, exist_ok=False)
    for fp, raw in staged:
        (output / f'spujob_{fp}_{len(raw)}.bin').write_bytes(raw)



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
        # Owner decision 2026-12-11: full builds run on this public repository
        # (the private Actions minutes quota ran out). This visibility gate was
        # removed together with the workflow's two other public-repo gates.
        print('prepare_recomp: public repository, private-release input allowed',
              file=sys.stderr)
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


def run_lift_opt(lifted, repo, work):
    """Run the post-lift passes (tools/lift_opt.py) on the PPU output, into a copy. DES_LIFT_OPT=0 opts out.

    drain,mem,cs,cr,vscr,vbyte,nan,tail (lift_opt.py DEFAULT_PASSES). so stays refused and noalias is never enabled
    (see REJECT_REASON in tools/lift_opt.py; noalias hangs clang-cl boot). The copy is deterministic so sccache can reuse the .obj files.
    Guest identifiers go to the private log only; CI prints the counts.
    """
    global STAGE
    if os.environ.get('DES_LIFT_OPT', '1') == '0':
        print('DES_LIFT_OPT=0: lifted PPU code used as generated')
        return lifted
    STAGE = 'lift_opt'
    dst = work / 'ppu_opt'
    # -j 1 on Windows: pool workers died at start-up there (lift_opt.py main(), NOTES fix 240)
    jobs = ['-j', '1'] if os.name == 'nt' else []
    started = time.monotonic()
    with (work / 'lift_opt-private.log').open('wb') as log:
        subprocess.run([sys.executable, str(repo / 'tools/lift_opt.py'), str(lifted), str(dst),
                        '--passes', 'drain,mem,cs,cr,vscr,vbyte,nan,tail', *jobs],
                       check=True, stdout=log, stderr=subprocess.STDOUT)
    for line in (work / 'lift_opt-private.log').read_text(encoding='utf-8', errors='replace').splitlines():
        if line.startswith('lift_opt: '):
            print(line)
    print('lift_opt: %.1f s' % (time.monotonic() - started))
    return validate_sources(dst)


# fix 88 (Round 54, TASK 3A): the PPU reservation filter, injected into the lifted ppu_recomp.h. The block is the one
# runtime/ppu/ppu_context.h defines (same guard, same hash), with the lifted struct's reserve_addr made a class whose
# operator= marks the filter. The SPU side skips its cross-TU ppu_resv_break_line call only when ppu_loader.cpp has seen
# PPU_RESV_ADDR_T (spu_coherency.c g_ppu_resv_filter_active), so the two parts are added together or not at all.
PPU_RESV_FILTER_BLOCK = """/* fix 88 (Round 54): lines a PPU thread has reserved (lwarx / ldarx), one bit per line, hashed. Same block as
 * runtime/ppu/ppu_context.h. Defined in runtime/spu/spu_coherency.c. */
#ifndef PPU_RESV_FILTER_WORDS
#define PPU_RESV_FILTER_WORDS 1024
#ifdef __cplusplus
extern "C" uint64_t g_ppu_resv_filter[PPU_RESV_FILTER_WORDS];
#else
extern uint64_t g_ppu_resv_filter[PPU_RESV_FILTER_WORDS];
#endif
static inline void ppu_resv_filter_mark(uint64_t ea)
{
    const uint32_t h = (uint32_t)(ea >> 7) & (PPU_RESV_FILTER_WORDS * 64 - 1);
    uint64_t* w = &g_ppu_resv_filter[h >> 6];
    const uint64_t m = 1ull << (h & 63);
    if (!(__atomic_load_n(w, __ATOMIC_ACQUIRE) & m)) __atomic_fetch_or(w, m, __ATOMIC_SEQ_CST);
}
static inline int ppu_resv_filter_test(uint32_t ea)
{
    const uint32_t h = (ea >> 7) & (PPU_RESV_FILTER_WORDS * 64 - 1);
    return (int)((__atomic_load_n(&g_ppu_resv_filter[h >> 6], __ATOMIC_ACQUIRE) >> (h & 63)) & 1);
}
#endif
#ifdef __cplusplus
struct ppu_resv_addr {
    uint64_t v;
    operator uint64_t() const { return v; }
    ppu_resv_addr& operator=(uint64_t a) { if (a) ppu_resv_filter_mark(a); v = a; return *this; }
};
static_assert(sizeof(ppu_resv_addr) == sizeof(uint64_t), "ppu_resv_addr size");
#define PPU_RESV_ADDR_T ppu_resv_addr
#else
#define PPU_RESV_ADDR_T uint64_t
#endif

"""


def ensure_ppu_resv_filter(ppu_dir):
    """Idempotent: add the Fix 88 filter to the lifted ppu_recomp.h. DES_PPU_RESV_FILTER=0 opts out.

    Prints one privacy-safe line: ppu_resv_filter: present | injected | skipped. Returns the same word.
    'present': the header already has PPU_RESV_ADDR_T. 'skipped': opt-out, or the header has no
    `uint64_t reserve_addr;` inside `typedef struct ppu_context`, so nothing is changed.
    """
    if os.environ.get('DES_PPU_RESV_FILTER', '1') == '0':
        result = 'skipped'
    else:
        header = Path(ppu_dir) / 'ppu_recomp.h'
        text = header.read_bytes().decode('utf-8', errors='surrogateescape') if header.is_file() else ''
        if 'PPU_RESV_ADDR_T' in text:
            result = 'present'
        else:
            start = re.search(r'typedef\s+struct\s+ppu_context\s*\{', text)
            end = text.find('} ppu_context;', start.end()) if start else -1
            body = text[start.start():end] if start and end >= 0 else ''
            if body and re.search(r'\buint64_t\s+reserve_addr\s*;', body):
                body = re.sub(r'\buint64_t\s+reserve_addr\s*;', 'PPU_RESV_ADDR_T reserve_addr;', body, count=1)
                text = text[:start.start()] + PPU_RESV_FILTER_BLOCK + body + text[end:]
                header.write_bytes(text.encode('utf-8', errors='surrogateescape'))
                result = 'injected'
            else:
                result = 'skipped'
    print('ppu_resv_filter: ' + result)
    return result


def run_spu_opt(spu, repo, work):
    """Run the post-lift SPU passes (tools/spu_opt.py) on the lifted SPU tree, into a copy. DES_SPU_OPT=0 opts out.

    lr_wait (Havok spu_0006..0009, fix 144), dispq (dispatcher spu_0001: fix 145 wait and fix 111 light wrch) and
    synth2 (spu_0010: the native gain-ramp and mixer fast paths, fix 152). The copy is deterministic. Guest
    identifiers go to the private log only; CI prints the spu_opt: count line.
    """
    global STAGE
    if os.environ.get('DES_SPU_OPT', '1') == '0':
        print('spu_opt: DES_SPU_OPT=0, lifted SPU code used as generated')
        return spu
    STAGE = 'spu_opt'
    dst = work / 'spu_opt'
    log_path = work / 'spu_opt-private.log'
    started = time.monotonic()
    with log_path.open('wb') as log:
        subprocess.run([sys.executable, str(repo / 'tools/spu_opt.py'), str(spu), str(dst)],
                       check=True, stdout=log, stderr=subprocess.STDOUT)
    for line in log_path.read_text(encoding='utf-8', errors='replace').splitlines():
        if line.startswith('spu_opt: '):
            print(line)
    print('spu_opt: %.1f s' % (time.monotonic() - started))
    return validate_spu(dst)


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
                # Match the PC port's text boundary only on a known exact ELF.
                recipe = pc_recipe(payload)
                lift_args = ['--code-end', hex(recipe[0]), '--chunks', '128'] if recipe else []
                if recipe:
                    print('Recognized tested PC-port ELF; using its text boundary and raw SPURS jobs')
                else:
                    print('Unknown ELF revision; no revision-specific PC offsets applied')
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
                                    '--output', str(output), '--jobs', '2', *lift_args],
                                   check=True, stdout=log, stderr=subprocess.STDOUT)
                    spu_output = work / 'spu'
                    STAGE = 'SPU discovery and lifting'
                    subprocess.run([sys.executable, str(tools / 'build_spu_workloads.py'),
                                    '--input', str(payload), '--lifted', str(spu_output),
                                    '--out', str(spu_output / 'spu_workloads.c'),
                                    '--constructor', '--merge-chunks'],
                                   check=True, stdout=log, stderr=subprocess.STDOUT)
                    if recipe:
                        STAGE = 'reviewed raw SPURS job lifting'
                        jobs_dir = work / 'raw_spu_jobs'
                        write_raw_spu_jobs(payload, recipe[1], jobs_dir)
                        subprocess.run([sys.executable, str(repo / 'tools/lift_spurs_jobs.py'),
                                        str(repo / 'ps3recomp'), str(jobs_dir), str(spu_output)],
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
            if spu is not None:
                spu = run_spu_opt(spu, repo, work)
            selected = run_lift_opt(selected, repo, work)
            ensure_ppu_resv_filter(selected)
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
