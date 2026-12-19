#!/usr/bin/env python3
"""Install Demon's Souls' official game update 1.04 (the Asian and Japanese discs) over the extracted disc files.

    tools/ps3_update.py install UPDATE.pkg GAME_DIR [--keys KEYFILE]
    tools/ps3_update.py download TITLE_ID DEST_DIR      # the update from Sony's own update server
    tools/ps3_update.py find TITLE_ID DIR...            # a matching update .pkg in these folders
    tools/ps3_update.py info UPDATE.pkg [--keys KEYFILE]

Sony still serves the updates of PS3 disc games to everyone (it is what a PS3 downloads when the disc goes in; a
tool such as rusty-psn shows them): no account, no licence, and an update is useless without the disc. Both the
Asian (BCAS-20071) and the Japanese (BCJS-30022) disc have one update, 1.04, from June 2009. Its EBOOT is almost
the USA build's code (the disc builds are from December 2008 / January 2009), so 1.04 gets the USA edits
(patches/lifted-code-asia104.patch / -japan104.patch; patches/asia104/README.md) and plays as the USA release does.

A PS3 keeps an update apart from the disc (/dev_hdd0/game/<id>/) and the game reads the newer files from there.
This puts them into the extracted disc tree instead, where every tool of this port (boss rush, the key icons,
translations) already looks:
  - each file of the update's USRDIR replaces the disc's file of that name (matched without regard to case: the
    disc's names are upper case, the update's lower case), when the disc has that folder; a folder the disc does
    not have is left out (the one update serves both discs: on the Japanese one its English / Korean / Chinese
    menu texts have no place, that disc's text is Japanese only);
  - a replaced disc file is kept in GAME_DIR/.disc_files/ (once; reinstalling never overwrites the backup);
  - the update's .sdat files (SDATA: encrypted with fixed keys, no licence) are the scripts the game opens; the
    disc also has each one unencrypted (.luabnd.dcx next to .luabnd.dcx.sdat), which this port's tools read, so
    those are replaced with the decrypted update too;
  - EBOOT.BIN is the update's (a free-licence NPDRM SELF; tools/decrypt_self.py decrypts it with the NPDRM keys
    tools/fetch_keys.py writes), and the old EBOOT.elf is removed so setup step 2 decrypts the new one;
  - GAME_DIR/.update (JSON) records what was installed; setup/region.py reads it.

Only the two known packages are installed (checked by SHA-256). The PKG, NPDRM and SDAT keys come from the
private key file tools/fetch_keys.py writes (RPCS3's public key_vault); none is in this repository.
"""
import argparse
import hashlib
import json
import os
import shutil
import struct
import sys
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import decrypt_self  # noqa: E402  (AES, the key file)

VERSION = '01.04'
# Sony's update server; the URL, size and SHA-256 are what that server lists for each disc's 1.04 update
UPDATES = {
    'BCAS20071': {
        'url': 'http://b0.ww.np.dl.playstation.net/tppkg/np/BCAS20071/BCAS20071_T3/5cdc77df61fca4c7/'
               'HP9000-BCAS20071_00-PATCH20090622000-A0104-V0103-PE.pkg',
        'size': 48414800,
        'sha256': '0ed420cebb0495414a7a00c7b58c0fa94d380095703b70f6c7948ce3132afb9a',
    },
    'BCJS30022': {
        'url': 'http://b0.ww.np.dl.playstation.net/tppkg/np/BCJS30022/BCJS30022_T5/24a9adbd40a409dd/'
               'JP9000-BCJS30022_00-PATCH20090622000-A0104-V0103-PE.pkg',
        'size': 48414800,
        'sha256': 'ae65e62e30606ea7a6022135a1533abbc71b32d139a1318d373f5e991eba01f6',
    },
}
MARKER = '.update'
BACKUP = '.disc_files'


class UpdateError(Exception):
    pass


def log(msg):
    print(msg, flush=True)


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def keys_load(path=None):
    if not path:
        import fetch_keys
        path = fetch_keys.default_path()
    if not os.path.isfile(path):
        raise UpdateError('no key file at %s: run tools/fetch_keys.py' % path)
    k = decrypt_self.Keys.load(path)
    try:
        return {n: k.get(n) for n in ('PKG_AES_KEY', 'SDAT_KEY', 'EDAT_KEY_0')}, path
    except Exception:
        raise UpdateError('the key file %s has no update keys: run tools/fetch_keys.py --force' % path)


# --- the PKG -----------------------------------------------------------------------------------------

class Pkg:
    """A retail PS3 PKG: header, then an AES-128-CTR data area (counter = the header's 16 bytes at 0x70 + block
    number) that starts with the item table (32-byte entries: name offset/size, data offset/size, flags)."""

    def __init__(self, path, pkg_key):
        self.f = open(path, 'rb')
        h = self.f.read(0xC0)
        if len(h) < 0xC0 or h[:4] != b'\x7fPKG':
            raise UpdateError('%s is not a PS3 package' % path)
        if struct.unpack('>H', h[4:6])[0] != 0x8000:
            raise UpdateError('%s is not a retail package' % path)
        self.count, = struct.unpack('>I', h[0x14:0x18])
        self.data_off, self.data_size = struct.unpack('>QQ', h[0x20:0x30])
        self.content_id = h[0x30:0x60].split(b'\0')[0].decode('ascii', 'replace')
        self.ctr = int.from_bytes(h[0x70:0x80], 'big')
        self.key = pkg_key

    def read(self, off, size):
        start = off & ~15
        self.f.seek(self.data_off + start)
        buf = self.f.read(size + off - start)
        iv = ((self.ctr + start // 16) & ((1 << 128) - 1)).to_bytes(16, 'big')
        return decrypt_self.aes_ctr(self.key, iv, buf)[off - start:off - start + size]

    def items(self):
        tbl = self.read(0, self.count * 32)
        for i in range(self.count):
            no, ns, fo, fs, flags, _ = struct.unpack('>IIQQII', tbl[i * 32:i * 32 + 32])
            name = self.read(no, ns).split(b'\0')[0].decode('utf-8')
            yield name, fo, fs, flags & 0xFF

    def data(self, off, size):
        out = bytearray()
        while len(out) < size:
            n = min(1 << 22, size - len(out))
            out += self.read(off + len(out), n)
        return bytes(out)


# --- SDATA (.sdat) -----------------------------------------------------------------------------------

def sdat_decrypt(d, keys):
    """An SDATA file (NPD container, flag 0x01000000: fixed keys, no licence) -> its plain contents. Per block n:
    key = AES-ECB(dev_hash ^ SDAT_KEY, dev_hash[:12] || be32(n)), unwrapped with EDAT_KEY_0 when the file says
    so, then AES-CBC with the NPD digest as IV (RPCS3's Crypto/unedat.cpp; ps3recomp's sdata_decrypt.h)."""
    AES = decrypt_self.AES
    if len(d) < 0x100 or d[:3] != b'NPD':
        raise UpdateError('not an SDATA file')
    digest, dev_hash = d[0x40:0x50], d[0x60:0x70]
    flags, block = struct.unpack('>II', d[0x80:0x88])
    size, = struct.unpack('>Q', d[0x88:0x90])
    if not flags & 0x01000000 or flags & 0x01 or not block or size > len(d):
        raise UpdateError('unsupported SDATA flags %#x' % flags)
    crypt_key = bytes(a ^ b for a, b in zip(dev_hash, keys['SDAT_KEY']))
    nblocks = (size + block - 1) // block
    ecb = AES.new(crypt_key, AES.MODE_ECB)
    out = bytearray()
    for n in range(nblocks):
        off = 0x100 + n * (0x20 + block) + 0x20 if flags & 0x20 else 0x100 + nblocks * 0x10 + n * block
        length = size - n * block if n == nblocks - 1 else block
        pad = (length + 15) & ~15
        if off + pad > len(d):
            raise UpdateError('truncated SDATA file')
        k = ecb.encrypt(dev_hash[:12] + struct.pack('>I', n))
        if flags & 0x08:
            k = AES.new(keys['EDAT_KEY_0'], AES.MODE_CBC, iv=bytes(16)).decrypt(k)
        out += AES.new(k, AES.MODE_CBC, iv=digest).decrypt(d[off:off + pad])[:length]
    return bytes(out)


# --- installing ----------------------------------------------------------------------------------------

def resolve(base, rel):
    """base/rel with each part matched without regard to case against what is on disk; (path, exists).
    None when a folder on the way does not exist."""
    cur = base
    parts = rel.split('/')
    for i, p in enumerate(parts):
        try:
            names = {n.lower(): n for n in os.listdir(cur)}
        except OSError:
            return None, False
        hit = names.get(p.lower())
        if hit is None:
            if i < len(parts) - 1:
                return None, False
            return os.path.join(cur, p), False
        cur = os.path.join(cur, hit)
    return cur, True


def put(game, usrdir, rel_usr, data, backup_rel):
    """Write data over USRDIR/rel_usr (case-matched), keeping the disc's file in .disc_files once."""
    dst, exists = resolve(usrdir, rel_usr)
    if dst is None:
        return None
    if exists:
        bk = os.path.join(game, BACKUP, backup_rel(dst))
        if not os.path.exists(bk):
            os.makedirs(os.path.dirname(bk), exist_ok=True)
            shutil.copy2(dst, bk)
    tmp = dst + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, dst)
    return dst


def title_of(game):
    sfo = os.path.join(game, 'PS3_GAME', 'PARAM.SFO')
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'setup'))
    import region
    with open(sfo, 'rb') as f:
        return region.sfo_title_id(f.read())


def installed(game):
    """The .update record of a game folder, or None."""
    try:
        with open(os.path.join(game, MARKER), encoding='utf-8') as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def install(pkg_path, game, keyfile=None):
    title = title_of(game)
    known = UPDATES.get(title)
    if not known:
        raise UpdateError('no update is known for this disc (%s)' % title)
    h = sha256(pkg_path)
    if h != known['sha256']:
        raise UpdateError('%s is not the %s %s update this port is made for (sha256 %s)'
                          % (os.path.basename(pkg_path), title, VERSION, h))
    keys, _ = keys_load(keyfile)
    pkg = Pkg(pkg_path, keys['PKG_AES_KEY'])
    if title not in pkg.content_id:
        raise UpdateError('the package is for %s, the game folder is %s' % (pkg.content_id, title))
    usrdir = os.path.join(game, 'PS3_GAME', 'USRDIR')
    def backup_rel(p):
        return os.path.relpath(p, game)
    n = skipped = 0
    for name, off, size, kind in pkg.items():
        if kind == 4 or not name.startswith('USRDIR/'):
            continue   # folders; PARAM.SFO / ICON0 / trophies: the disc's stay
        rel = name[len('USRDIR/'):]
        data = pkg.data(off, size)
        dst = put(game, usrdir, rel, data, backup_rel)
        if dst is None:
            skipped += 1
            continue
        n += 1
        if rel.lower().endswith('.sdat'):
            plain = rel[:-len('.sdat')]
            p, exists = resolve(usrdir, plain)
            if exists:   # the disc's unencrypted copy of this file: the update's, decrypted
                put(game, usrdir, plain, sdat_decrypt(data, keys), backup_rel)
                n += 1
        if rel.upper() == 'EBOOT.BIN':
            for e in ('EBOOT.elf', 'EBOOT.ELF'):
                p = os.path.join(usrdir, e)
                if os.path.isfile(p):
                    bk = os.path.join(game, BACKUP, 'PS3_GAME', 'USRDIR', 'EBOOT.elf')
                    if not os.path.exists(bk):
                        os.makedirs(os.path.dirname(bk), exist_ok=True)
                        shutil.move(p, bk)
                    else:
                        os.remove(p)
    with open(os.path.join(game, MARKER), 'w', encoding='utf-8') as f:
        json.dump({'title_id': title, 'version': VERSION, 'pkg_sha256': h, 'files': n}, f, indent=1)
    log('  update %s installed: %d files%s' % (VERSION, n, ' (%d left out: no such folder on this disc)' % skipped
                                                     if skipped else ''))
    return n


def find(title, dirs):
    known = UPDATES.get(title)
    if not known:
        return None
    for d in dirs:
        if not d or not os.path.isdir(d):
            continue
        for f in sorted(os.listdir(d)):
            p = os.path.join(d, f)
            if f.lower().endswith('.pkg') and title in f.upper() and os.path.getsize(p) == known['size'] \
                    and sha256(p) == known['sha256']:
                return p
    return None


def download(title, dest, timeout=60):
    known = UPDATES.get(title)
    if not known:
        raise UpdateError('no update is known for %s' % title)
    os.makedirs(dest, exist_ok=True)
    out = os.path.join(dest, known['url'].rsplit('/', 1)[1])
    if os.path.isfile(out) and sha256(out) == known['sha256']:
        return out
    tmp = out + '.part'
    req = urllib.request.Request(known['url'], headers={'User-Agent': 'demons-souls-recomp ps3_update.py'})
    h = hashlib.sha256()
    got = 0
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r, open(tmp, 'wb') as f:
            while True:
                b = r.read(1 << 20)
                if not b:
                    break
                f.write(b); h.update(b); got += len(b)
                print('\r  %d of %d MB' % (got >> 20, known['size'] >> 20), end='', flush=True)
        print(flush=True)
    except OSError as e:
        raise UpdateError('could not download the update from Sony (%s)' % e)
    if got != known['size'] or h.hexdigest() != known['sha256']:
        os.remove(tmp)
        raise UpdateError('the downloaded update is not the expected file (%d bytes, sha256 %s)' % (got, h.hexdigest()))
    os.replace(tmp, out)
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('install'); p.add_argument('pkg'); p.add_argument('game'); p.add_argument('--keys')
    p = sub.add_parser('download'); p.add_argument('title'); p.add_argument('dest')
    p = sub.add_parser('find'); p.add_argument('title'); p.add_argument('dirs', nargs='+')
    p = sub.add_parser('info'); p.add_argument('pkg'); p.add_argument('--keys')
    a = ap.parse_args(argv)
    try:
        if a.cmd == 'install':
            install(a.pkg, a.game, a.keys)
        elif a.cmd == 'download':
            print(download(a.title, a.dest))
        elif a.cmd == 'find':
            r = find(a.title, a.dirs)
            if not r:
                return 1
            print(r)
        else:
            keys, _ = keys_load(a.keys)
            pkg = Pkg(a.pkg, keys['PKG_AES_KEY'])
            log('%s: %d items' % (pkg.content_id, pkg.count))
            for name, off, size, kind in pkg.items():
                log('  %s %10d %s' % ('d' if kind == 4 else 'f', size, name))
    except UpdateError as e:
        log('error: %s' % e)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
