"""Mods folder: drop mod archives (.zip / .7z / .rar, as downloaded from Nexus Mods) into mods/ and the game runs
with them. Nothing to unpack or copy by hand, and game/ is never changed.

  python tools/make_mods.py            imports what is new in mods/ and builds or refreshes game_mods/
  python tools/make_mods.py --list     says what each archive in mods/ does, changes nothing

How it works:
- Each archive is unpacked once into mods/.cache/ (a fresh folder; names checked first: no absolute paths, no '..',
  no links or devices, size limits). Nothing from an archive is ever run: an archive with a program in it (.exe,
  .dll, .bat, .sh, .py ...) is refused as a whole -- it is a tool, not a file mod.
- The files are matched to the game's own files, whatever folder the archive puts them in and in any letter case:
  the first folder that is one of the game's (param, menu, parts, map, msg ...) is where USRDIR starts; a file with
  no such folder is matched by its name or path ending when that names exactly one game file. Backups the archive
  ships (backup/, Original/, recovery/ ...), readmes and files the game would never read are left out. A file the
  same as the game's is left out too, so it never hides another mod's change.
- An archive with the same file in several folders holds several versions of the mod (cheat / no cheat ...): the
  first is used unless mods/choices.txt names another ("<archive name> = <version folder>").
- game_mods/ = hard links to game/ (no extra space), with each mod's files linked in over them in name order:
  the later archive wins a file both change, and that is said. Each replaced file is removed from game_mods/
  first (it is a hard link shared with game/), so game/ is never written. Taking an archive out of mods/ and
  starting again puts the game's own file back.
- A mod that changes only the loose twin of a file the game reads as .dcx gets the .dcx written from it (and an
  event script gets its .sdat name), so the change is not silently ignored.

Archives: .zip with Python's own zipfile; .7z / .rar with bsdtar (Windows 10+ has it as tar.exe, macOS as tar)
or, failing that, 7z / 7zz / 7za and unrar / unar. game_mods/MODS_INSTALLED.txt lists what came from where.
"""
import hashlib
import json
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import souls_formats as sf   # noqa: E402

USR = os.path.join('PS3_GAME', 'USRDIR')
STAMP = 'MODS_BUILT.json'
REPORT = 'MODS_INSTALLED.txt'
VERSION = 3                                  # bump when the matching rules change: every archive is read again
ARCHIVES = ('.zip', '.7z', '.rar')
MAX_TOTAL = 16 << 30                         # unpacked size of one archive
MAX_FILE = 4 << 30
MAX_FILES = 200000
PROGRAMS = {'exe', 'dll', 'bat', 'cmd', 'com', 'ps1', 'vbs', 'js', 'msi', 'scr', 'sh', 'py', 'pyc', 'jar', 'so',
            'dylib', 'app', 'apk', 'reg', 'lnk'}
DOCS = {'txt', 'md', 'ini', 'json', 'jpg', 'jpeg', 'png', 'gif', 'bmp', 'webp', 'pdf', 'url', 'nfo', 'rtf', 'html',
        'htm', 'docx', 'doc', 'xml', 'log', 'ds_store'}
SKIP_DIRS = {'backup', 'backups', 'original', 'originals', 'recovery', 'for manual install', 'vanilla', 'uninstall',
             '__macosx'}


def log(msg):
    print('  ' + msg)


# ------------------------------------------------------------------------------------------------ the game's files

class Game:
    def __init__(self, game_dir):
        self.dir = game_dir
        self.usr = os.path.join(game_dir, USR)
        self.files = {}                          # 'param/gameparam/gameparamna.parambnd.dcx' -> real relative path
        self.dirs = set()                        # lower-case relative folders
        for d, ds, fs in os.walk(self.usr):
            rd = os.path.relpath(d, self.usr).replace(os.sep, '/')
            if rd != '.':
                self.dirs.add(rd.lower())
            for f in fs:
                rel = f if rd == '.' else rd + '/' + f
                self.files[rel.lower()] = rel
        self.tops = {k.split('/')[0] for k in self.dirs if '/' not in k}
        self.by_name = {}
        for k in self.files:
            self.by_name.setdefault(k.rsplit('/', 1)[-1], []).append(k)
        self.suffixes = {suffix(k) for k in self.files}

    def path(self, key):
        return os.path.join(self.usr, *self.files[key].split('/'))


def suffix(name):
    """'a01_drawparam.parambnd.dcx' -> 'parambnd.dcx' (what kind of file it is)."""
    base = name.rsplit('/', 1)[-1]
    return base.split('.', 1)[1] if '.' in base else ''


def sha1(p):
    h = hashlib.sha1()
    with open(p, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


# --------------------------------------------------------------------------------------------- unpacking, safely

class Refused(Exception):
    pass


class ReadFail(Refused):
    """A tool could not read the archive (another tool may)."""


class NoTool(Refused):
    """Nothing installed can unpack this kind of archive: not remembered, so installing one is enough."""


def check_name(name):
    n = name.replace('\\', '/')
    if not n or '\0' in n or n.startswith('/') or re.match(r'^[A-Za-z]:', n) or len(n) > 400:
        raise Refused('unsafe file name in the archive: %r' % name)
    parts = [p for p in n.split('/') if p not in ('', '.')]
    if any(p == '..' for p in parts):
        raise Refused('unsafe file name in the archive: %r' % name)
    return '/'.join(parts)


def check_listing(entries):
    """entries: [(name, size, kind)] with kind 'f' file, 'd' folder, other = link / device. Raises Refused."""
    total = 0
    if len(entries) > MAX_FILES:
        raise Refused('more than %d files' % MAX_FILES)
    for name, size, kind in entries:
        check_name(name)
        if kind not in ('f', 'd'):
            raise Refused('the archive has a link or special file (%s); only plain files are taken' % name)
        if size > MAX_FILE:
            raise Refused('%s is bigger than %d GB' % (name, MAX_FILE >> 30))
        total += size
        ext = name.rsplit('.', 1)[-1].lower() if '.' in name.rsplit('/', 1)[-1] else ''
        if kind == 'f' and ext in PROGRAMS:
            raise Refused('it contains a program (%s). Programs are never run from mods/: this is a tool, not a '
                          'file mod. If it makes game files, run it yourself and put what it makes in a .zip' %
                          name.replace('\\', '/').rsplit('/', 1)[-1])
    if total > MAX_TOTAL:
        raise Refused('it unpacks to more than %d GB' % (MAX_TOTAL >> 30))


def unzip(archive, out):
    with zipfile.ZipFile(archive) as z:
        infos = z.infolist()
        ents = []
        for i in infos:
            mode = (i.external_attr >> 16) & 0o170000
            kind = 'd' if i.is_dir() else ('f' if mode in (0, stat.S_IFREG) else 'l')
            ents.append((i.filename, i.file_size, kind))
        check_listing(ents)
        for i in infos:
            if i.is_dir():
                continue
            dst = os.path.join(out, *check_name(i.filename).split('/'))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            left = i.file_size
            with z.open(i) as src, open(dst, 'xb') as f:     # 'x': never through something already there
                for b in iter(lambda: src.read(1 << 20), b''):
                    left -= len(b)
                    if left < 0:
                        raise Refused('%s unpacks bigger than the archive says' % i.filename)
                    f.write(b)


def find_tool(names):
    for n in names:
        p = shutil.which(n)
        if p:
            return p
    if os.name == 'nt':                          # 7-Zip's installer does not put it on PATH
        for env in ('ProgramFiles', 'ProgramW6432', 'ProgramFiles(x86)'):
            for n in names:
                p = os.path.join(os.environ.get(env, ''), '7-Zip', n + '.exe')
                if os.environ.get(env) and os.path.isfile(p):
                    return p
    return None


def bsdtar():
    if os.name == 'nt':
        p = os.path.join(os.environ.get('SystemRoot', r'C:\Windows'), 'System32', 'tar.exe')
        if os.path.isfile(p):
            return p
    for n in ('bsdtar', 'tar'):
        p = shutil.which(n)
        if p:
            try:
                v = subprocess.run([p, '--version'], capture_output=True, text=True, timeout=20).stdout
            except (OSError, subprocess.SubprocessError):
                continue
            if 'bsdtar' in v or 'libarchive' in v:
                return p
    return None


def run(cmd, what):
    r = subprocess.run(cmd, capture_output=True, timeout=3600, stdin=subprocess.DEVNULL)
    if r.returncode != 0:
        last = (r.stderr or r.stdout).decode('utf-8', 'replace').strip().splitlines()[-1:] or ['error']
        raise ReadFail('%s could not read it (%s)' % (what, last[0]))
    return r.stdout.decode('utf-8', 'replace')


def list_bsdtar(tool, archive):
    ents = []
    for line in run([tool, '-tvf', archive], 'bsdtar').splitlines():
        m = re.match(r'^([-dlbcps])\S*\s+\S+\s+\S+\s+\S+\s+(\d+)\s+\S+\s+\S+\s+\S+\s(.*)$', line)
        if not m:
            raise Refused('bsdtar listing not understood: %r' % line)
        name = m.group(3)
        if m.group(1) in 'lh' and ' -> ' in name:
            name = name.split(' -> ')[0]
        ents.append((name, int(m.group(2)), {'-': 'f', 'd': 'd'}.get(m.group(1), 'l')))
    return ents


def list_7z(tool, archive):
    ents, cur = [], {}
    for line in run([tool, 'l', '-slt', '-ba', '--', archive], '7-Zip').splitlines() + ['']:
        if not line.strip():
            if 'Path' in cur:
                attr = cur.get('Attributes', '')
                kind = 'd' if cur.get('Folder') == '+' or attr.startswith('D') else 'f'
                if 'lrwx' in attr or cur.get('Symbolic Link'):
                    kind = 'l'
                ents.append((cur['Path'], int(cur.get('Size') or 0), kind))
            cur = {}
            continue
        k, _, v = line.partition(' = ')
        cur[k.strip()] = v
    return ents


def list_unrar(tool, archive):
    ents, cur = [], {}
    for line in run([tool, 'vt', '-idcdp', '--', archive], 'unrar').splitlines() + ['']:
        s = line.strip()
        if not s:
            if 'Name' in cur:
                t = cur.get('Type', 'File')
                ents.append((cur['Name'], int(cur.get('Size') or 0),
                             'f' if t == 'File' else 'd' if t == 'Directory' else 'l'))
            cur = {}
            continue
        k, _, v = s.partition(': ')
        cur[k] = v
    return ents


def unpack_external(archive, out):
    """bsdtar, then unrar (.rar), then 7-Zip: the next one is tried when one cannot read the archive (Ubuntu
    24.04's bsdtar 3.7.2 fails on some RAR4 archives, e.g. Boletaria Reborn v2.1). A safety refusal is final."""
    rar = archive.lower().endswith('.rar')
    tries = []
    t = bsdtar()
    if t:
        tries.append(('bsdtar', lambda: check_listing(list_bsdtar(t, archive)),
                      lambda: run([t, '-xf', archive, '-C', out, '--no-same-owner', '--no-same-permissions'], 'bsdtar')))
    u = find_tool(('unrar',)) if rar else None
    if u:
        tries.append(('unrar', lambda: check_listing(list_unrar(u, archive)),
                      lambda: run([u, 'x', '-o-', '-idq', '-ol-', '--', archive, out + os.sep], 'unrar')))
    z = find_tool(('7z', '7zz', '7za'))
    if z and (not rar or 'Rar' in run([z, 'i'], '7-Zip')):
        tries.append(('7-Zip', lambda: check_listing(list_7z(z, archive)),
                      lambda: run([z, 'x', '-y', '-snl-', '-o' + out, '--', archive], '7-Zip')))
    errors = []
    for name, listing, extract in tries:
        try:
            listing()
            extract()
            return
        except ReadFail as e:
            errors.append(str(e))
            for n in os.listdir(out):            # what the failed tool left behind
                p = os.path.join(out, n)
                shutil.rmtree(p) if os.path.isdir(p) and not os.path.islink(p) else os.remove(p)
    ext = os.path.splitext(archive)[1]
    if errors:
        raise NoTool('%s; %s' % ('; '.join(errors), '7-Zip (7-zip.org) can read more %s files: install it and '
                                 'start again' % ext if rar or ext == '.7z' else 'the archive may be damaged'))
    raise NoTool('nothing here can unpack %s files: install bsdtar (libarchive-tools), or 7-Zip and unrar' % ext)


def unpack(archive, out):
    if archive.lower().endswith('.zip'):
        unzip(archive, out)
    else:
        unpack_external(archive, out)
    # whatever the unpacker did: plain files and folders only, inside out, sizes as checked
    total = 0
    for d, ds, fs in os.walk(out):
        for n in ds + fs:
            p = os.path.join(d, n)
            st = os.lstat(p)
            if not (stat.S_ISREG(st.st_mode) or stat.S_ISDIR(st.st_mode)):
                raise Refused('the archive made a link or special file (%s)' % os.path.relpath(p, out))
            if stat.S_ISREG(st.st_mode):
                total += st.st_size
                ext = n.rsplit('.', 1)[-1].lower() if '.' in n else ''
                if ext in PROGRAMS:
                    raise Refused('it contains a program (%s)' % n)
    if total > MAX_TOTAL:
        raise Refused('it unpacks to more than %d GB' % (MAX_TOTAL >> 30))


# ------------------------------------------------------------------------------------------- matching to the game

def is_reshade(files):
    return any(f.lower().endswith('.ini') and b'Techniques=' in open(p, 'rb').read(1 << 16) for f, p in files)


def match(game, files):
    """files: [(relative path in the archive, real path)] -> {version prefix: {game key: real path}}, notes,
    {game key: real path} of the original files the archive keeps for undoing it (backup/, Original/ ...)."""
    versions, notes, unknown, other, bases = {}, [], [], {}, {}
    for rel, real in files:
        parts = rel.split('/')
        low = [p.lower() for p in parts]
        if any(p in SKIP_DIRS for p in low[:-1]):
            # the mod's own copy of the original: what it was made from (Royal HUD's Original/ is the EU menu)
            i = max(i for i, p in enumerate(low[:-1]) if p in SKIP_DIRS)
            k = next(('/'.join(low[j:]) for j in range(i + 1, len(low) - 1) if low[j] in game.tops), None)
            if k in game.files:
                bases[k] = real
            continue
        base = low[-1]
        key = prefix = None
        for i in range(len(parts) - 1):
            if low[i] in game.tops:
                key, prefix = '/'.join(low[i:]), '/'.join(parts[:i])
                break
        if key is None:
            # no game folder in the path: the file's name, or the end of its path, must name exactly one game file
            hits = game.by_name.get(base, [])
            for n in range(len(low) - 1, 0, -1):
                tail = '/'.join(low[-n - 1:])
                th = [k for k in hits if k == tail or k.endswith('/' + tail)]
                if len(th) == 1:
                    hits = th
                    break
            if len(hits) == 1:
                key = hits[0]
                # the version prefix: the folder the file sits in, minus the part that matched the game's path
                matched = hits[0].split('/')[:-1]
                pp = parts[:-1]
                while matched and pp and pp[-1].lower() == matched[-1]:
                    pp, matched = pp[:-1], matched[:-1]
                prefix = '/'.join(pp)
            else:
                if suffix(base) in game.suffixes:
                    unknown.append(rel)
                elif base.rsplit('.', 1)[-1] not in DOCS:
                    other.setdefault('.' + base.rsplit('.', 1)[-1] if '.' in base else base, []).append(rel)
                continue
        if key not in game.files:
            parent = key.rsplit('/', 1)[0] if '/' in key else ''
            if ' ' in base or suffix(base) not in game.suffixes:
                continue                                 # 'default mtd.mtdbnd.dcx', instructions.txt ...
            if parent and parent not in game.dirs:
                notes.append('%s: the game has no folder %s (made for another release?) - left out' % (rel, parent))
                continue
            # gameparamna / talkparamna: the USA / Europe discs' own files; the Asian and Japanese discs have
            # none and read gameparam / talkparam, so the file would sit there unread
            m = re.match(r'(.+)na(\.[a-z.]+)$', base)
            twin = (parent + '/' if parent else '') + m.group(1) + m.group(2) if m else None
            if twin in game.files:
                notes.append('%s: made for the USA / Europe disc (this disc reads %s instead) - left out'
                             % (rel, game.files[twin]))
                continue
        versions.setdefault(prefix, {})[key] = real
    for u in unknown:
        notes.append('%s: matches no single game file - left out' % u)
    # Warpmod-style mXX.patch files: a mod manager's recipe for script/mXX.luabnd.dcx.sdat (the disc's encrypted
    # file -> a plain DCX). When the archive also has that script file next to it, the patch adds nothing.
    have = {rel.lower() for rel, _ in files}
    covered = []
    for rel in other.get('.patch', []):
        d, _, f = rel.replace('\\', '/').rpartition('/')
        m = re.match(r'(m\d\d)\.patch$', f.lower())
        if m and ((d + '/' if d else '') + 'script/' + m.group(1) + '.luabnd.dcx.sdat').lower() in have:
            covered.append(rel)
    if covered:
        other['.patch'] = [r for r in other['.patch'] if r not in covered]
        if not other['.patch']:
            del other['.patch']
        notes.append('%d .patch file%s left out: each one only recreates a script/mXX.luabnd.dcx.sdat file this '
                     'archive already has, so nothing is missing' % (len(covered), '' if len(covered) == 1 else 's'))
    for ext, rels in sorted(other.items()):
        notes.append('%d %s file%s left out: the game does not read them (a mod manager of its own may be needed '
                     'for this part)' % (len(rels), ext, '' if len(rels) == 1 else 's'))
    return versions, notes, bases


def same_as_game(game, key, real):
    if key not in game.files:
        return False
    gp = game.path(key)
    return os.path.getsize(gp) == os.path.getsize(real) and sha1(gp) == sha1(real)


# --------------------------------------------------------------------------------------------------- the cache

def archive_id(path):
    st = os.stat(path)
    name = re.sub(r'[^A-Za-z0-9._-]+', '_', os.path.basename(path))[:80]
    return '%s-%d-%d' % (name, st.st_size, st.st_mtime_ns // 1000000)


def import_archive(game, path, cache):
    """-> manifest dict (cached in mods/.cache/<id>/manifest.json)."""
    cid = archive_id(path)
    cdir = os.path.join(cache, cid)
    mpath = os.path.join(cdir, 'manifest.json')
    gid = game_id(game)
    if os.path.isfile(mpath):
        try:
            m = json.load(open(mpath, encoding='utf-8'))
            if m.get('version') == VERSION and m.get('game') == gid and not m.get('retry'):
                return m
        except (OSError, ValueError):
            pass
    m = {'version': VERSION, 'game': gid, 'archive': os.path.basename(path), 'versions': {}, 'notes': []}
    tmp = cdir + '.tmp'
    for p in (tmp, cdir):
        if os.path.isdir(p):
            shutil.rmtree(p)
    os.makedirs(os.path.join(tmp, 'files'))
    try:
        log('unpacking %s ...' % os.path.basename(path))
        unpack(path, os.path.join(tmp, 'files'))
        files = []
        root = os.path.join(tmp, 'files')
        for d, ds, fs in os.walk(root):
            for f in fs:
                p = os.path.join(d, f)
                files.append((os.path.relpath(p, root).replace(os.sep, '/'), p))
        versions, notes, bases = match(game, files)
        reshade = is_reshade(files)
        for v in list(versions):
            ch = {k: os.path.relpath(r, root).replace(os.sep, '/') for k, r in versions[v].items()
                  if not same_as_game(game, k, r)}
            if ch:
                m['versions'][v] = ch
        m['notes'] = notes
        keys = {k for ch in m['versions'].values() for k in ch}
        m['bases'] = {k: os.path.relpath(r, root).replace(os.sep, '/') for k, r in bases.items() if k in keys}
        used = {r for ch in m['versions'].values() for r in ch.values()} | set(m['bases'].values())
        for rel, p in files:                     # keep only what a version uses
            if rel not in used:
                os.remove(p)
        us_only = [n for n in notes if 'made for the USA / Europe disc' in n]
        if us_only and m['versions']:
            # half a mod: its maps / parts would point at item and object rows that only its gameparamna has
            # (Removed Armor Restrictions, The Nexus Reimagined on the Asian / Japanese discs)
            m['versions'] = {}
            m['refused'] = ('made for the USA / Europe disc: its gameparamna cannot be used on this disc, and the '
                            'rest of it needs it (%d file%s left out)' % (len(us_only), '' if len(us_only) == 1 else 's'))
        elif not m['versions']:
            m['refused'] = ('a ReShade preset (a picture filter for RPCS3), not a game file mod' if reshade
                            else 'no Demon\'s Souls game files in it that differ from yours')
    except Refused as e:
        m['refused'] = str(e)
        if isinstance(e, NoTool):
            m['retry'] = True                    # looked at again on the next start (a tool may be installed by then)
    except (OSError, zipfile.BadZipFile, subprocess.SubprocessError, ValueError) as e:
        m['refused'] = 'could not be read (%s)' % e
    if 'refused' in m:
        shutil.rmtree(os.path.join(tmp, 'files'), ignore_errors=True)
    with open(os.path.join(tmp, 'manifest.json'), 'w', encoding='utf-8') as f:
        json.dump(m, f, indent=1)
    os.rename(tmp, cdir)
    return m


def game_id(game):
    """Which game the matching was done against (a different release or a translation reads archives again)."""
    p = os.path.join(game.dir, 'PS3_GAME', 'PARAM.SFO')
    h = hashlib.sha1(open(p, 'rb').read() if os.path.isfile(p) else b'')
    h.update(str(len(game.files)).encode())
    return h.hexdigest()[:16]


def read_choices(mods_dir):
    out = {}
    p = os.path.join(mods_dir, 'choices.txt')
    if os.path.isfile(p):
        for line in open(p, encoding='utf-8', errors='replace'):
            if '=' in line and not line.lstrip().startswith('#'):
                a, b = line.split('=', 1)
                out[a.strip().lower()] = b.strip().replace('\\', '/').strip('/').lower()
    return out


def pick_version(m, choices):
    vs = sorted(m['versions'])
    if len(vs) == 1:
        return vs[0], None
    want = choices.get(m['archive'].lower()) or choices.get(os.path.splitext(m['archive'])[0].lower())
    pick = next((v for v in vs if want is not None and (v.lower() == want or v.lower().endswith('/' + want))), vs[0])
    names = ', '.join(v.rsplit('/', 1)[-1] or '(top)' for v in vs)
    return pick, ('%d versions in it (%s): using %s. To use another, add a line to mods/choices.txt: %s = <one of '
                  'them>' % (len(vs), names, pick.rsplit('/', 1)[-1] or '(top)', os.path.splitext(m['archive'])[0]))


def mod_archives(mods_dir):
    if not os.path.isdir(mods_dir):
        return []
    return sorted((f for f in os.listdir(mods_dir) if f.lower().endswith(ARCHIVES) and not f.startswith('.')
                   and os.path.isfile(os.path.join(mods_dir, f))), key=str.lower)


# ------------------------------------------------------------------------------------------- textures (TPF) by name

# Textures that differ between the USA and Europe discs (all of menu, font and other compared): a mod made from the
# other disc's file carries that disc's publisher logo, which is not a change the mod means to make.
REGION_TEXTURES = {'menu/menu.tpf': {'Logo_03', 'Logo_04'}}


def is_tpf(key):
    return key.endswith('.tpf') or key.endswith('.tpf.dcx')


def tpf_raw(path):
    with open(path, 'rb') as f:
        raw = f.read()
    if raw[:4] in (b'DCX\0', b'DCP\0'):
        raw = sf.dcx_decompress(raw)[0]
    if raw[:4] != b'TPF\0' or raw[0x0C] != 2:
        raise ValueError('not a PS3 TPF')
    return raw


def tpf_read(raw):
    """-> [{name, head (format .. remap), tail, data}] in the file's order."""
    n, flag2 = struct.unpack_from('>i', raw, 8)[0], raw[0x0D]
    es = 28 + (4 if flag2 else 0)
    out = []
    for i in range(n):
        o = 0x10 + i * es
        off, size = struct.unpack_from('>Ii', raw, o)
        no = struct.unpack_from('>I', raw, o + es - 8)[0]
        end = struct.unpack_from('>I', raw, o + es)[0] if i + 1 < n else len(raw)
        out.append({'name': raw[no:raw.index(b'\0', no)], 'head': raw[o + 8:o + es - 8],
                    'tail': raw[o + es - 4:o + es], 'data': raw[off:off + size],
                    'pad': raw[off + size:end] if 0 <= end - off - size < 128 else b''})
    return out


def tpf_write(like, ents):
    """A TPF with these entries, laid out as the game's own files are (the header of `like`, the game's file: names
    right after the table, every texture's data on a 128-byte boundary, the size field padded or not as there)."""
    flag2 = like[0x0D]
    es = 28 + (4 if flag2 else 0)
    old = tpf_read(like)
    old_start = struct.unpack_from('>I', like, 0x10)[0] if old else 0
    padded = old and struct.unpack_from('>I', like, 4)[0] != sum(len(e['data']) for e in old)
    names = b''
    name_off = []
    base = 0x10 + es * len(ents)
    for e in ents:
        name_off.append(base + len(names))
        names += e['name'] + b'\0'
    start = base + len(names)
    if not ents:
        hdr = bytearray(like[:0x10])
        struct.pack_into('>Ii', hdr, 4, 0, 0)
        return bytes(hdr)
    start = old_start if old and start <= old_start else (start + 127) // 128 * 128
    data = bytearray()
    offs = []
    for e in ents:
        offs.append(start + len(data))
        data += e['data']
        n = -len(data) % 128
        data += e['pad'] if len(e.get('pad', b'')) == n else bytes(n)   # the file's own filler where it fits
    hdr = bytearray(like[:0x10])
    struct.pack_into('>I', hdr, 4, len(data) if padded else sum(len(e['data']) for e in ents))
    struct.pack_into('>i', hdr, 8, len(ents))
    table = bytearray()
    for e, off, no in zip(ents, offs, name_off):
        table += struct.pack('>Ii', off, len(e['data'])) + e['head'] + struct.pack('>I', no) + e['tail']
    out = hdr + table + names
    return bytes(out + bytes(start - len(out)) + data)


def merge_tpf(game, logical, layers):
    """layers: [(path, archive, path of the archive's own original or None)] in load order -> (TPF bytes, notes,
    {(winner, loser): [texture names]}).
    Starts from the game's file; each archive puts in only the textures it changed (against its own original when
    it ships one, else against the game's), so archives changing different textures of one file all count."""
    src = game.path(logical + '.dcx') if logical + '.dcx' in game.files else game.path(logical)
    like = tpf_raw(src)
    cur = tpf_read(like)
    pos = {e['name']: i for i, e in enumerate(cur)}
    game_tex = {e['name']: e for e in cur}
    region = {n.encode() for n in REGION_TEXTURES.get(logical, ())}
    by, notes, clash = {}, [], {}
    hl = len(cur[0]['head']) if cur else None
    for path, owner, base in layers:
        mod = tpf_read(tpf_raw(path))
        ref = {e['name']: e for e in tpf_read(tpf_raw(base))} if base else game_tex
        if hl is not None and any(len(e['head']) != hl for e in mod):
            raise ValueError('%s: its %s is laid out differently from the game\'s' % (owner, logical))
        kept = []
        for e in mod:
            r = ref.get(e['name'])
            if r is not None and (r['head'], r['data']) == (e['head'], e['data']):
                continue                             # not changed by this archive
            if e['name'] in region and not base:
                kept.append(e['name'].decode('shift_jis'))
                continue
            if e['name'] in by:
                c = cur[pos[e['name']]]
                if (c['head'], c['data']) == (e['head'], e['data']):
                    continue                         # the same picture in both: nothing to choose
                clash.setdefault((owner, by[e['name']]), []).append('%s:%s' % (
                    logical.rsplit('/', 1)[-1], e['name'].decode('shift_jis')))
            by[e['name']] = owner
            if e['name'] in pos:
                cur[pos[e['name']]] = e
            else:
                pos[e['name']] = len(cur)
                cur.append(e)
        if kept:
            notes.append('%s: %s kept as your disc has it (%s was made from another release\'s file)' %
                         (logical, ', '.join(kept), owner))
    return tpf_write(like, cur), notes, clash



# ---------------------------------------------------------------------------------------------------- building

def link_tree(src, dst):
    for d, ds, fs in os.walk(src):
        if d == src:   # a translation's backup of the original files is not part of the game
            ds[:] = [x for x in ds if not x.endswith('_backup') and x != '.disc_files']   # nor the update's
        t = os.path.join(dst, os.path.relpath(d, src))
        os.makedirs(t, exist_ok=True)
        for f in fs:
            tp = os.path.join(t, f)
            if os.path.exists(tp):
                if os.path.samefile(os.path.join(d, f), tp):
                    continue
                os.remove(tp)
            try:
                os.link(os.path.join(d, f), tp)
            except OSError:
                shutil.copy2(os.path.join(d, f), tp)


def place(game, dst, key, src=None, data=None):
    """game_mods/<USRDIR>/<key> = src (a cache file, hard-linked) or data; never written through a link."""
    rel = game.files.get(key)
    if rel is None:                              # a new file: the game's folder spelling, then the mod's name
        parent, name = key.rsplit('/', 1) if '/' in key else ('', key)
        rel = (game_dir_case(game, parent) + '/' if parent else '') + name
    p = os.path.join(dst, USR, *rel.split('/'))
    os.makedirs(os.path.dirname(p), exist_ok=True)
    if os.path.lexists(p):
        os.remove(p)
    if src is not None:
        try:
            os.link(src, p)
        except OSError:
            shutil.copy2(src, p)
    else:
        with open(p, 'xb') as f:
            f.write(data)
    gp = os.path.join(game.dir, USR, *rel.split('/'))
    if os.path.exists(gp) and os.path.samefile(gp, p):
        raise SystemExit('internal error: %s would change game/' % rel)
    return rel


def game_dir_case(game, low):
    out = []
    for i, part in enumerate(low.split('/')):
        sub = '/'.join(low.split('/')[:i + 1])
        real = next((k for k in game.files.values() if k.lower().startswith(sub + '/')), None)
        out.append(real.split('/')[i] if real else part)
    return '/'.join(out)


def twins(game, plan):
    """Extra files a mod's change needs so the game sees it: the .dcx the game reads made from a loose file the mod
    changed, and an event script's .sdat. -> {key: ('data', bytes) | ('link', path)}"""
    extra = {}
    for key, (src, owner) in plan.items():
        if not key.endswith('.dcx') and key + '.dcx' in game.files and key + '.dcx' not in plan:
            raw, info = sf.dcx_decompress(open(game.path(key + '.dcx'), 'rb').read())
            extra[key + '.dcx'] = (('data', sf.dcx_compress(open(src, 'rb').read(), info)), owner)
        if key.startswith('script/') and key.endswith('.dcx') and key + '.sdat' in game.files \
                and key + '.sdat' not in plan:
            extra[key + '.sdat'] = (('link', src), owner)
    return extra


SAVES_REL = os.path.join('dev_hdd0', 'home', '00000001', 'savedata')
KEEP_BACKUPS = 10


def backup_saves(gamedata, why):
    """Copy the saves (<gamedata>/dev_hdd0/.../savedata) to <gamedata>/mod_backups/<date time>/ before playing with
    another set of mods: a mod that adds items or changes params leaves them in the save, and a save made with
    it may not load the same without it. The newest KEEP_BACKUPS stay."""
    if not gamedata:
        return
    src = os.path.join(gamedata, SAVES_REL)
    if not os.path.isdir(src) or not os.listdir(src):
        return
    import time
    root = os.path.join(gamedata, 'mod_backups')
    name = time.strftime('%Y-%m-%d_%H-%M-%S')
    dst = os.path.join(root, name)
    n = 1
    while os.path.exists(dst):
        n += 1
        dst = os.path.join(root, '%s_%d' % (name, n))
    shutil.copytree(src, os.path.join(dst, 'savedata'))
    with open(os.path.join(dst, 'WHY.txt'), 'w', encoding='utf-8', newline='\n') as f:
        f.write(why + '\n\nTo go back: put this savedata folder in place of %s (with the game closed).\n' % src)
    for old in sorted(d for d in os.listdir(root) if os.path.isdir(os.path.join(root, d)))[:-KEEP_BACKUPS]:
        shutil.rmtree(os.path.join(root, old), ignore_errors=True)
    log('mods changed: your saves were copied to %s first' % dst)


def build(game_dir, mods_dir, dst, list_only=False, gamedata=None):
    game = Game(game_dir)
    cache = os.path.join(mods_dir, '.cache')
    os.makedirs(cache, exist_ok=True)
    archives = mod_archives(mods_dir)
    choices = read_choices(mods_dir)
    plan, report, active, layers = {}, [], [], {}
    for a in archives:
        m = import_archive(game, os.path.join(mods_dir, a), cache)
        cdir = os.path.join(cache, archive_id(os.path.join(mods_dir, a)))
        if 'refused' in m:
            report.append('%s: NOT USED - %s' % (a, m['refused']))
            for n in m.get('notes', []):   # why its files were left out (another release ...)
                report.append('    ' + n)
            continue
        v, vnote = pick_version(m, choices)
        files = m['versions'][v]
        over = sorted({plan[k][1] for k in files if k in plan and not is_tpf(k)})
        for k, r in files.items():
            path = os.path.join(cdir, 'files', *r.split('/'))
            if is_tpf(k):                        # textures: merged by name below, both twins as one
                lg = k[:-4] if k.endswith('.dcx') else k
                b = m.get('bases', {}).get(k) or m.get('bases', {}).get(lg if k.endswith('.dcx') else k + '.dcx')
                lay = layers.setdefault(lg, [])
                ent = (path, a, os.path.join(cdir, 'files', *b.split('/')) if b else None, k)
                if lay and lay[-1][1] == a:          # the archive has both twins: the .dcx is the one the game reads
                    if k.endswith('.dcx'):
                        lay[-1] = ent
                else:
                    lay.append(ent)
            else:
                plan[k] = (path, a)
        active.append((a, archive_id(os.path.join(mods_dir, a)), v))
        report.append('%s: %d files' % (a, len(files)) + (' (%s)' % vnote if vnote else ''))
        for o in over:
            report.append('    overrides %s in the files both change' % o)
        for n in m['notes']:
            report.append('    ' + n)
    # cache folders of archives no longer in mods/
    keep = {archive_id(os.path.join(mods_dir, a)) for a in archives}
    for d in os.listdir(cache):
        if d not in keep and os.path.isdir(os.path.join(cache, d)):
            shutil.rmtree(os.path.join(cache, d), ignore_errors=True)
    # textures: one archive's file as it is, unless archives share it, it ships its own original, or it changes a
    # region texture (then merged texture by texture)
    tpf_data, clashes = {}, {}
    for lg, lay in sorted(layers.items()):
        need = len(lay) > 1 or any(b for _, _, b, _ in lay)
        if not need and lg in REGION_TEXTURES:
            try:
                g = {e['name']: e for e in tpf_read(tpf_raw(game.path(lg + '.dcx') if lg + '.dcx' in game.files
                                                           else game.path(lg)))}
                need = any(e['name'].decode('shift_jis') in REGION_TEXTURES[lg] and
                           (g.get(e['name']) or {}).get('data') != e['data'] for e in tpf_read(tpf_raw(lay[0][0])))
            except (OSError, ValueError, struct.error):
                need = False
        if not need or (lg not in game.files and lg + '.dcx' not in game.files):
            for path, a, b, k in lay:
                plan[k] = (path, a)
            continue
        try:
            data, notes, clash = merge_tpf(game, lg, [(path, a, b) for path, a, b, k in lay])
        except (OSError, ValueError, struct.error, IndexError) as e:
            report.append('    %s: could not be merged texture by texture (%s); %s wins it whole' % (lg, e, lay[-1][1]))
            plan[lay[-1][3]] = (lay[-1][0], lay[-1][1])
            continue
        tpf_data[lg] = (data, ', '.join(dict.fromkeys(a for _, a, _, _ in lay)))
        report.extend('    ' + n for n in notes)
        for k, v in clash.items():
            clashes.setdefault(k, []).extend(v)
    for (win, lose), texs in sorted(clashes.items()):
        report.append('    %s overrides %s in %d texture%s both change (%s%s)' % (
            win, lose, len(texs), '' if len(texs) == 1 else 's', ', '.join(texs[:4]), ', ...' if len(texs) > 4 else ''))
    for line in report:
        log(line)
    if list_only:
        return None
    if not active:
        return None

    stamp = {'tool': hashlib.sha256(open(os.path.abspath(__file__), 'rb').read()).hexdigest(),
             'game': game_id(game), 'mods': active,
             # update 1.04 (tools/ps3_update.py) replaces files of game/: links made before it hold the old ones
             'update': sha1(os.path.join(game_dir, '.update')) if os.path.isfile(os.path.join(game_dir, '.update'))
             else None,
             'translation': sorted(d for d in os.listdir(game_dir) if d.endswith('_backup'))}
    sp = os.path.join(dst, STAMP)
    old = {}
    if os.path.isfile(sp):
        try:
            old = json.load(open(sp, encoding='utf-8'))
        except (OSError, ValueError):
            old = {}
    stamp = json.loads(json.dumps(stamp))       # as it reads back (tuples are lists there)
    if {k: old.get(k) for k in stamp} == stamp and os.path.isfile(os.path.join(dst, USR, 'EBOOT.elf')):
        log('game_mods is up to date')
        return dst
    if old.get('mods') != stamp['mods']:
        backup_saves(gamedata, 'Mods before: %s\nMods now: %s' % (
            ', '.join(m[0] for m in old.get('mods') or []) or 'none', ', '.join(m[0] for m in stamp['mods'])))
    if os.path.isfile(sp):
        os.remove(sp)
    # what the last build put in: take it out, so game/'s own file is linked back (or a mod's new file is gone)
    for rel in old.get('placed', []):
        p = os.path.join(dst, USR, *rel.split('/'))
        if os.path.lexists(p):
            os.remove(p)
    log('game_mods: hard links to game/ ...')
    link_tree(game_dir, dst)
    placed = []
    for key, (src, owner) in sorted(plan.items()):
        placed.append(place(game, dst, key, src=src))
    for key, ((kind, v), owner) in sorted(twins(game, plan).items()):
        placed.append(place(game, dst, key, src=v if kind == 'link' else None, data=v if kind == 'data' else None))
    for lg, (data, owners) in sorted(tpf_data.items()):
        if lg in game.files:
            placed.append(place(game, dst, lg, data=data))
        if lg + '.dcx' in game.files:
            info = sf.dcx_decompress(open(game.path(lg + '.dcx'), 'rb').read())[1]
            dcx = sf.dcx_compress(data, info)
            assert sf.dcx_decompress(dcx)[0] == data
            placed.append(place(game, dst, lg + '.dcx', data=dcx))
    with open(os.path.join(dst, REPORT), 'w', encoding='utf-8', newline='\n') as f:
        f.write('game_mods = game/ + these archives from mods/, in this order (a later one wins a file both '
                'change):\n\n' + '\n'.join(report) + '\n\nFiles:\n')
        for key, (src, owner) in sorted(plan.items()):
            f.write('  %s  <- %s\n' % (game.files.get(key, key), owner))
        for lg, (data, owners) in sorted(tpf_data.items()):
            f.write('  %s (+ .dcx)  <- textures from %s\n' % (game.files.get(lg, lg), owners))
    stamp['placed'] = placed
    with open(sp, 'w', encoding='utf-8') as f:
        json.dump(stamp, f, indent=1)
    log('game_mods ready: %d files from %d mod%s' % (len(placed), len(active), '' if len(active) == 1 else 's'))
    return dst


def main():
    import argparse
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--list', action='store_true', help='say what each archive does, change nothing')
    ap.add_argument('--game', default=os.path.join(ROOT, 'game'))
    ap.add_argument('--mods', default=os.path.join(ROOT, 'mods'))
    ap.add_argument('--out', default=os.path.join(ROOT, 'game_mods'))
    ap.add_argument('--saves', help='gamedata folder whose saves are backed up when the mods change '
                    '(default: gamedata/ next to game_mods/, only for the default --out)')
    a = ap.parse_args()
    if not os.path.isdir(os.path.join(a.game, USR)):
        sys.exit('no game/ yet -- run the setup first')
    if os.path.realpath(a.out) == os.path.realpath(a.game):
        sys.exit('--out must not be the game folder')
    # the saves are backed up when the set of mods changes -- only for the real game_mods (or --saves given)
    # (PS3_GAMEDATA_ROOT when the player moved them, as the Mac launcher allows; a Wine path Z:\... is not one here)
    gamedata = a.saves
    if not gamedata and os.path.realpath(a.out) == os.path.realpath(os.path.join(ROOT, 'game_mods')):
        env = os.environ.get('PS3_GAMEDATA_ROOT', '')
        gamedata = env if env and os.path.isdir(env) else os.path.join(ROOT, 'gamedata')

    def plain_again():
        # mods were played and now none are: back the saves up once, and forget that set
        sp = os.path.join(a.out, STAMP)
        if os.path.isfile(sp):
            try:
                had = json.load(open(sp, encoding='utf-8')).get('mods') or []
            except (OSError, ValueError):
                had = []
            if had:
                backup_saves(gamedata, 'Mods before: %s\nMods now: none (the plain game)' % ', '.join(m[0] for m in had))
            os.remove(sp)
        sys.exit(3)                              # the launchers then run the plain game

    if not mod_archives(a.mods):
        cache = os.path.join(a.mods, '.cache')
        if os.path.isdir(cache):                 # every archive taken out: their unpacked files go too
            shutil.rmtree(cache, ignore_errors=True)
        log('no mod archives in %s' % a.mods)
        if not a.list:
            plain_again()
        sys.exit(3)
    if build(a.game, a.mods, a.out, list_only=a.list, gamedata=gamedata) is None and not a.list:
        plain_again()


if __name__ == '__main__':
    main()
