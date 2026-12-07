"""Tests for tools/make_mods.py (Windows, or Linux / macOS with 7z on PATH): made-up archives against real game trees (read only), no game run.
python tools/tests/test_make_mods.py <repo> <usa game dir> <asia 1.04 game dir> <work dir>"""
import hashlib, io, json, os, shutil, subprocess, sys, zipfile

REPO, USA, ASIA, WORK = [os.path.abspath(a) for a in sys.argv[1:5]]
TOOL = os.path.join(REPO, 'tools', 'make_mods.py')
USR = os.path.join('PS3_GAME', 'USRDIR')
TAR = os.path.join(os.environ.get('SystemRoot', r'C:\Windows'), 'System32', 'tar.exe')


def make7z(archive, stage, top):
    """<archive>.7z holding <stage>/<top>: Windows' tar.exe (bsdtar) there, 7z elsewhere (Linux, macOS)."""
    if os.name == 'nt':
        return subprocess.run([TAR, '--format', '7zip', '-cf', archive, '-C', stage, top], capture_output=True, text=True)
    return subprocess.run(['7z', 'a', '-bd', archive, top], cwd=stage, capture_output=True, text=True)
fails = []


def sha(p):
    return hashlib.sha1(open(p, 'rb').read()).hexdigest()


def check(name, cond, info=''):
    print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else '  ' + str(info)[-1500:]))
    if not cond:
        fails.append(name)


def run(game, mods, out, *extra):
    r = subprocess.run([sys.executable, '-I', TOOL, '--game', game, '--mods', mods, '--out', out, *extra],
                       capture_output=True, text=True, encoding='utf-8', errors='replace')
    return r.returncode, r.stdout + r.stderr


def fresh(name):
    d = os.path.join(WORK, name)
    if os.path.isdir(d):
        shutil.rmtree(d)
    os.makedirs(os.path.join(d, 'mods'))
    return d, os.path.join(d, 'mods'), os.path.join(d, 'game_mods')


def zipfrom(path, entries):
    with zipfile.ZipFile(path, 'w') as z:
        for n, data in entries.items():
            z.writestr(n, data)


def real(game, rel):
    return os.path.join(game, USR, *rel.split('/'))


def snapshot(game, rels):
    return {r: (sha(real(game, r)), os.stat(real(game, r)).st_mtime_ns) for r in rels}


# files used, from the game itself
P_TALK = 'PARAM/GAMEPARAM/talkparam.param'
P_MOVE = 'PARAM/GAMEPARAM/moveparam.param'
P_NA = 'PARAM/GAMEPARAM/gameparamna.parambnd.dcx'
watch_usa = [P_TALK, P_MOVE, P_NA]
before_usa = snapshot(USA, watch_usa)
before_asia = snapshot(ASIA, [P_TALK, P_MOVE])

# 1. zip, Nexus style folder ("Files/PARAM/..."), any case -> game_mods has it, game/ untouched
d, mods, out = fresh('t1')
mod_talk = open(real(USA, P_TALK), 'rb').read()[:-4] + b'MOD1'
zipfrom(os.path.join(mods, 'A_talk.zip'), {'Files/param/gameparam/TalkParam.param': mod_talk, 'readme.txt': b'hi'})
rc, log = run(USA, mods, out)
check('zip: builds (rc 0)', rc == 0, log)
check('zip: modded file in game_mods', open(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'talkparam.param'), 'rb').read() == mod_talk)
check('zip: game_mods file is not game/\'s inode',
      not os.path.samefile(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'talkparam.param'), real(USA, P_TALK)))
check('zip: unchanged files are hard links to game/',
      os.path.samefile(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'moveparam.param'), real(USA, P_MOVE)))
check('zip: game/ untouched', snapshot(USA, watch_usa) == before_usa)
rep = open(os.path.join(out, 'MODS_INSTALLED.txt'), encoding='utf-8').read()
check('zip: report names the archive', 'A_talk.zip' in rep, rep)

# 2. second run: up to date, nothing rebuilt
rc, log = run(USA, mods, out)
check('rerun: up to date', rc == 0 and 'up to date' in log, log)

# 3. second archive changing the same file + another: later name wins, said so
mod_talk2 = mod_talk[:-4] + b'MOD2'
mod_move = open(real(USA, P_MOVE), 'rb').read()[:-4] + b'MOVE'
zipfrom(os.path.join(mods, 'B_both.zip'), {'PARAM/GAMEPARAM/talkparam.param': mod_talk2,
                                           'PARAM/GAMEPARAM/moveparam.param': mod_move})
rc, log = run(USA, mods, out)
check('two mods: builds', rc == 0, log)
check('two mods: later archive wins', open(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'talkparam.param'), 'rb').read() == mod_talk2)
check('two mods: override reported', 'overrides A_talk.zip' in log, log)

# 4. take B out: talkparam back to A's, moveparam back to the game's own (hard link again)
os.remove(os.path.join(mods, 'B_both.zip'))
rc, log = run(USA, mods, out)
check('remove one: builds', rc == 0, log)
check('remove one: A again', open(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'talkparam.param'), 'rb').read() == mod_talk)
check('remove one: game file linked back',
      os.path.samefile(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'moveparam.param'), real(USA, P_MOVE)))
check('remove one: cache of B gone', not any(x.startswith('B_both') for x in os.listdir(os.path.join(mods, '.cache'))))

# 5. take all out: exit 3 (launchers play plain game), cache gone
os.remove(os.path.join(mods, 'A_talk.zip'))
rc, log = run(USA, mods, out)
check('none left: exit 3', rc == 3, log)
check('none left: cache removed', not os.path.isdir(os.path.join(mods, '.cache')))

# 6. 7z made with Windows tar.exe (bsdtar), dcx twin written from a loose file
d, mods, out = fresh('t6')
st = os.path.join(d, 'stage')
os.makedirs(os.path.join(st, 'PARAM', 'GAMEPARAM'))
open(os.path.join(st, 'PARAM', 'GAMEPARAM', 'moveparam.param'), 'wb').write(mod_move)
r = make7z(os.path.join(mods, 'C_move.7z'), st, 'PARAM')
check('7z: archive made', r.returncode == 0, r.stderr)
rc, log = run(USA, mods, out)
check('7z: builds via bsdtar', rc == 0 and 'unpacking C_move.7z' in log, log)
check('7z: modded file', open(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'moveparam.param'), 'rb').read() == mod_move)

# 6b. loose gameparamna changed -> .dcx written too (US)
d, mods, out = fresh('t6b')
raw = open(real(USA, 'PARAM/GAMEPARAM/gameparamna.parambnd'), 'rb').read()
modraw = raw[:-4] + b'GPNA'
zipfrom(os.path.join(mods, 'D_gp.zip'), {'mod/param/gameparam/gameparamna.parambnd': modraw})
rc, log = run(USA, mods, out)
sys.path.insert(0, os.path.join(REPO, 'tools'))
import souls_formats as sf
dcx = open(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'gameparamna.parambnd.dcx'), 'rb').read()
check('dcx twin: written from the loose file', rc == 0 and sf.dcx_decompress(dcx)[0] == modraw, log)

# 7. same US gameparamna mod on the Asian 1.04 disc: left out, said why
d, mods, out = fresh('t7')
zipfrom(os.path.join(mods, 'D_gp.zip'), {'mod/param/gameparam/gameparamna.parambnd.dcx': dcx,
                                         'msg/na_english/item.msgbnd.dcx': b'x' * 100})
rc, log = run(ASIA, mods, out)
check('asia: US-only param left out with reason', 'made for the USA / Europe disc' in log, log)
check('asia: na_english left out', 'no folder msg/na_english' in log, log)
check('asia: nothing usable -> plain game (exit 3)', rc == 3, log)
check('asia: no gameparamna placed', not os.path.exists(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'gameparamna.parambnd.dcx')))

# 7b. a US param mod that also changes shared files (maps, parts): refused as a whole on the Asian disc, since
# the shared files would point at rows only its gameparamna has (Removed Armor Restrictions, Nexus Reimagined)
d, mods, out = fresh('t7b')
zipfrom(os.path.join(mods, 'D_half.zip'), {'Files/param/gameparam/gameparamna.parambnd.dcx': dcx,
                                           'Files/PARAM/GAMEPARAM/moveparam.param': mod_move})
rc, log = run(ASIA, mods, out)
check('asia: half-usable US mod refused whole', 'NOT USED - made for the USA / Europe disc' in log and rc == 3, log)
rc, log = run(USA, mods, out)
check('usa: the same mod is used', rc == 0 and 'D_half.zip: 2 files' in log, log)

# 8. a shared param mod on the Asian disc works
d, mods, out = fresh('t8')
amove = open(real(ASIA, P_MOVE), 'rb').read()[:-4] + b'ASIA'
zipfrom(os.path.join(mods, 'E.zip'), {'PARAM/GAMEPARAM/moveparam.param': amove})
rc, log = run(ASIA, mods, out)
check('asia: shared param mod builds', rc == 0 and open(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'moveparam.param'), 'rb').read() == amove, log)
check('asia: .disc_files not copied into game_mods', not os.path.exists(os.path.join(out, '.disc_files')))
check('asia: game/ untouched', snapshot(ASIA, [P_TALK, P_MOVE]) == before_asia)

# 9. update installed after game_mods was made -> rebuilt (stamp has game/.update)
st_before = json.load(open(os.path.join(out, 'MODS_BUILT.json'), encoding='utf-8'))
check('update: stamp records game/.update', st_before.get('update') is not None, st_before.get('update'))
fake = os.path.join(d, 'fakegame')       # a hard-link copy of the Asian tree whose .update changes
shutil.copytree(ASIA, fake, copy_function=os.link, ignore=shutil.ignore_patterns('.disc_files'))
out2 = os.path.join(d, 'game_mods2')
rc, log = run(fake, mods, out2)
check('update: first build', rc == 0, log)
os.remove(os.path.join(fake, '.update'))
open(os.path.join(fake, '.update'), 'w').write('another update\n')
tp = os.path.join(fake, USR, 'PARAM', 'GAMEPARAM', 'talkparam.param')   # the update replaced a file (new inode)
data = open(tp, 'rb').read()
os.remove(tp)
open(tp, 'wb').write(data[:-3] + b'UPD')
rc, log = run(fake, mods, out2)
check('update: rebuilt, not "up to date"', rc == 0 and 'up to date' not in log, log)
check('update: new game file linked', os.path.samefile(os.path.join(out2, USR, 'PARAM', 'GAMEPARAM', 'talkparam.param'), tp))
check('update: Asian tree untouched', snapshot(ASIA, [P_TALK, P_MOVE]) == before_asia)

# 10. refused archives
d, mods, out = fresh('t10')
zipfrom(os.path.join(mods, 'bad1_traversal.zip'), {'../../evil.param': b'x'})
zipfrom(os.path.join(mods, 'bad2_abs.zip'), {'/abs/PARAM/GAMEPARAM/talkparam.param': b'x'})
zipfrom(os.path.join(mods, 'bad3_prog.zip'), {'PARAM/GAMEPARAM/talkparam.param': mod_talk, 'tools/run.bat': b'@echo hi'})
open(os.path.join(mods, 'bad4_notzip.zip'), 'wb').write(b'not a zip at all')
zi = zipfile.ZipInfo('PARAM/link.param')
zi.create_system = 3
zi.external_attr = (0o120777 << 16)
with zipfile.ZipFile(os.path.join(mods, 'bad5_link.zip'), 'w') as z:
    z.writestr(zi, '../../../Windows/win.ini')
zipfrom(os.path.join(mods, 'bad6_backslash.zip'), {'..\\..\\evil.param': b'x'})
st = os.path.join(d, 'stage7')
os.makedirs(os.path.join(st, 'PARAM', 'GAMEPARAM'))
open(os.path.join(st, 'PARAM', 'GAMEPARAM', 'talkparam.param'), 'wb').write(mod_talk)
open(os.path.join(st, 'PARAM', 'x.exe'), 'wb').write(b'MZ')
make7z(os.path.join(mods, 'bad7_prog.7z'), st, 'PARAM')
open(os.path.join(mods, 'bad8_fake.rar'), 'wb').write(b'Rar!\x1a\x07\x00 broken')
rc, log = run(USA, mods, out)
for n in ('bad1_traversal.zip', 'bad2_abs.zip', 'bad3_prog.zip', 'bad4_notzip.zip', 'bad5_link.zip',
          'bad6_backslash.zip', 'bad7_prog.7z', 'bad8_fake.rar'):
    check('refused: ' + n, (n + ': NOT USED') in log, log)
check('refused: nothing escaped the cache', not os.path.exists(os.path.join(d, 'evil.param'))
      and not os.path.exists(os.path.join(WORK, 'evil.param')))
check('refused: all bad -> exit 3', rc == 3, log)
check('refused: game/ untouched', snapshot(USA, watch_usa) == before_usa)

# 11. ReShade preset and a mod identical to the game
d, mods, out = fresh('t11')
zipfrom(os.path.join(mods, 'reshade.zip'), {'DeS.ini': b'Techniques=SMAA\n'})
zipfrom(os.path.join(mods, 'same.zip'), {'PARAM/GAMEPARAM/talkparam.param': open(real(USA, P_TALK), 'rb').read()})
rc, log = run(USA, mods, out)
check('reshade: refused as ReShade', 'ReShade' in log, log)
check('identical: refused, no differences', 'differ from yours' in log, log)

# 12. versions: two folders with the same file, choices.txt picks the second
d, mods, out = fresh('t12')
zipfrom(os.path.join(mods, 'V.zip'), {'Cheat/PARAM/GAMEPARAM/moveparam.param': mod_move,
                                      'Normal/PARAM/GAMEPARAM/moveparam.param': amove[:0] + mod_move[:-4] + b'NORM'})
rc, log = run(USA, mods, out)
first = open(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'moveparam.param'), 'rb').read()
open(os.path.join(mods, 'choices.txt'), 'w').write('V.zip = Normal\n')
rc2, log2 = run(USA, mods, out)
second = open(os.path.join(out, USR, 'PARAM', 'GAMEPARAM', 'moveparam.param'), 'rb').read()
check('versions: first by default, choices.txt switches', rc == 0 and rc2 == 0 and first[-4:] == b'MOVE'
      and second[-4:] == b'NORM', log + log2)

# 13. --list changes nothing
d, mods, out = fresh('t13')
zipfrom(os.path.join(mods, 'A.zip'), {'PARAM/GAMEPARAM/talkparam.param': mod_talk})
rc, log = run(USA, mods, out, '--list')
check('--list: says, builds nothing', rc == 0 and 'A.zip: 1 files' in log and not os.path.exists(out), log)

# 14. path with spaces and non-ASCII name
d, mods, out = fresh('t14 sp\u00e9cial')
zipfrom(os.path.join(mods, 'Mod \u00e9 [v2] & co.zip'), {'PARAM/GAMEPARAM/talkparam.param': mod_talk})
rc, log = run(USA, mods, out)
check('odd names: builds', rc == 0 and os.path.isfile(os.path.join(out, 'MODS_BUILT.json')), log)

# 15. saves backed up when the set of mods changes (first mod, another added, all taken out), not when it is the same
d, mods, out = fresh('t15')
gd = os.path.join(d, 'gamedata')
sv = os.path.join(gd, 'dev_hdd0', 'home', '00000001', 'savedata', 'BLUS30443DEMONSS005')
os.makedirs(sv)
open(os.path.join(sv, 'USER.DAT'), 'wb').write(b'save')
bk = os.path.join(gd, 'mod_backups')
count = lambda: len(os.listdir(bk)) if os.path.isdir(bk) else 0
zipfrom(os.path.join(mods, 'A_talk.zip'), {'PARAM/GAMEPARAM/talkparam.param': mod_talk})
rc, log = run(USA, mods, out, '--saves', gd)
check('backup: first mod -> saves copied', rc == 0 and count() == 1 and 'saves were copied' in log, log)
rc, log = run(USA, mods, out, '--saves', gd)
check('backup: same mods -> none', rc == 0 and count() == 1, log)
zipfrom(os.path.join(mods, 'B_move.zip'), {'PARAM/GAMEPARAM/moveparam.param': mod_move})
rc, log = run(USA, mods, out, '--saves', gd)
check('backup: mod added -> copied', rc == 0 and count() == 2, log)
for n in os.listdir(mods):
    if n.endswith('.zip'):
        os.remove(os.path.join(mods, n))
rc, log = run(USA, mods, out, '--saves', gd)
check('backup: all taken out -> copied, exit 3', rc == 3 and count() == 3, log)
rc, log = run(USA, mods, out, '--saves', gd)
check('backup: still none -> no more copies', rc == 3 and count() == 3, log)
b = sorted(os.listdir(bk))[0]
check('backup: holds the save', open(os.path.join(bk, b, 'savedata', 'BLUS30443DEMONSS005', 'USER.DAT'), 'rb').read() == b'save')

print('\n%d failed' % len(fails) + (': ' + ', '.join(fails) if fails else ''))
sys.exit(1 if fails else 0)
