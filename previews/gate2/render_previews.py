"""Regenerate five static 1920x1080 setup-screen previews and contact sheet.
Requires Pillow; uses the exact bundled font and CC0 prompt files that the Xbox UI uses.
"""
from PIL import Image, ImageDraw, ImageFont, ImageFilter, ImageEnhance
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
OUT=Path(__file__).resolve().parent
ASSETS=ROOT/'xbox'/'Assets'
wall=Image.open(OUT/'background.jpg').convert('RGB').resize((1920,1080))
logo_src=Image.open(OUT/'wordmark.png').convert('RGBA')
logo=Image.new('RGBA',logo_src.size,(212,164,74,0)); logo.putalpha(logo_src.getchannel('A'))
DISPLAY=ASSETS/'fonts'/'Cinzel-VF.ttf'; BODY=ASSETS/'fonts'/'SourceSans3-VF.ttf'; MONO='/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf'
ICONS={n:Image.open(ASSETS/'icons'/f'xbox_{n}.png').convert('RGBA') for n in ('a','b','x','y','lb','rb','dpad','view','menu')}
CURRENT=None
C={'bg':'#0E1014','surface':'#171A20','elev':'#1E2229','border':'#3A404A','gold':'#D4A44A','goldsoft':'#3A3020','primary':'#F2EFE9','muted':'#B4B0A8','green':'#7FBF7A','red':'#E8705F','blue':'#00A8E8'}
def font(sz,b=False,mono=False,display=False):
    f=ImageFont.truetype(MONO if mono else DISPLAY if display else BODY,sz)
    if not mono: f.set_variation_by_axes([700 if b else 400] if display else [700 if b else 400])
    return f

def icon(d,name,x,y,size=36):
    sprite=ICONS[name].resize((size,size),Image.Resampling.LANCZOS)
    CURRENT.alpha_composite(sprite,(int(x),int(y)))
def bg():
    art=ImageEnhance.Brightness(wall.filter(ImageFilter.GaussianBlur(7))).enhance(.50)
    base=Image.new('RGB',(1920,1080),C['bg'])
    im=Image.blend(art,base,.62).convert('RGBA')
    shade=Image.new('RGBA',(1920,1080),(0,0,0,0)); d=ImageDraw.Draw(shade)
    d.rectangle((0,0,1920,1080),fill=(14,16,20,65)); im=Image.alpha_composite(im,shade)
    return im

def panel(d,box,fill=C['surface'],outline=C['border'],r=8,w=2):
    d.rounded_rectangle(box,radius=r,fill=fill,outline=outline,width=w)
def text(d,xy,s,sz=24,color=C['primary'],bold=False,mono=False,display=False):
    d.text(xy,s,font=font(sz,bold,mono,display),fill=color)
def fitted(d,xy,s,maxw,sz=24,color=C['primary'],bold=False,mono=False,display=False):
    f=font(sz,bold,mono,display)
    while d.textbbox((0,0),s,font=f)[2] > maxw and sz>15:
        sz-=1; f=font(sz,bold,mono,display)
    d.text(xy,s,font=f,fill=color)
def header(im,tab):
    global CURRENT
    CURRENT=im
    d=ImageDraw.Draw(im)
    text(d,(96,38),"DEMON'S SOULS — XBOX EDITION",30,C['primary'],True,display=True)
    text(d,(1440,42),"XBOX SERIES X  •  D3D12",21,C['primary'],True)
    tabs=['1. Home','2. Install Guide','3. USB Browser','4. Options','5. Debug & Logs']
    for i,label in enumerate(tabs):
        x=96+i*330; text(d,(x,116),label,24,C['primary'] if i==tab else C['muted'],i==tab,display=True)
        if i==tab: d.rectangle((x,159,x+300,163),fill=C['gold'])
    d.line((96,178,1824,178),fill=C['border'],width=2)
    d.rectangle((0,974,1920,1080),fill=C['surface']); d.line((0,974,1920,974),fill=C['border'],width=2)
    # Genuine Kenney CC0 Xbox Series controller PNG prompts, matching the app.
    items=[('lb','Tabs'),('dpad','Navigate / scroll'),('a','Select / enter'),('b','Back / up'),('x','Rescan'),('y','Choose / export'),('view','Browser'),('menu','Options')]
    x=96
    for glyph,label in items:
        size=36 if glyph not in ('view','menu') else 38
        icon(d,glyph,x,995,size); x+=size+8
        text(d,(x,1003),label,17,C['muted']); x+=len(label)*8+23

def save(im,name):
    im.convert('RGB').save(OUT/name,format='PNG',optimize=True)

# 1. Home
im=bg(); header(im,0); d=ImageDraw.Draw(im)
panel(d,(96,220,1100,600)); text(d,(136,244),'READY',44,C['green'],True,display=True)
text(d,(136,312),'Valid decrypted ELF image  •  7F 45 4C 46',24,C['green'])
fitted(d,(136,352),r'Path  E:\DemonSouls\PS3_GAME\USRDIR\EBOOT.elf',900,22,C['muted'],mono=True)
text(d,(136,392),'Title ID  BLUS30443',23,C['primary'])
panel(d,(136,486,756,546),C['elev'],C['gold'],6,3); icon(d,'a',236,497,38); text(d,(284,500),"LAUNCH DEMON'S SOULS",24,C['gold'],True)
icon(d,'x',136,556,34); text(d,(178,563),'Rescan storage',20,C['muted'])
cards=[('Install Guide','Files, decrypt, USB, Dev Mode, controls'),('USB Browser','Choose any game folder; validate EBOOT'),('Options / Settings','Display, audio, controller, storage'),('Debug & Logs','Hardware, safe mode, live ds_boot.log')]
for i,(a,b) in enumerate(cards):
    y=220+i*132; panel(d,(1140,y,1824,y+116),C['surface'],C['gold'] if i==0 else C['border'],7,2)
    text(d,(1168,y+22),a,27,C['primary'],True,display=True); fitted(d,(1168,y+66),b,625,21,C['muted'])
# Use the supplied wordmark as the hero artwork; preserve its transparency.
mark=logo.copy(); mark.thumbnail((420,154),Image.Resampling.LANCZOS); im.alpha_composite(mark,(96,710))
d=ImageDraw.Draw(im); text(d,(535,746),'XBOX SERIES X|S DEV MODE',28,C['gold'],True,display=True); text(d,(535,792),'A focused setup and recovery shell for the game.',23,C['muted'])
save(im,'home-1920x1080.png')

# 2. Install Guide
im=bg(); header(im,1); d=ImageDraw.Draw(im)
chapters=['1. Game Files','2. Decrypt','3. USB Drive','4. Dev Mode','5. Controller Map']
for i,c in enumerate(chapters):
 y=220+i*84; active=i==4; panel(d,(96,y,520,y+72),C['goldsoft'] if active else C['surface'],C['gold'] if active else C['border'],7,2); text(d,(122,y+21),c,24,C['primary'],active,display=True)
panel(d,(560,220,1824,940)); text(d,(600,246),'CONTROLLER MAP  /  DUALSHOCK 3 TO XBOX SERIES X|S',30,C['gold'],True,display=True)
text(d,(600,302),'The familiar PlayStation controls map directly to Xbox prompts.',24,C['primary'])
text(d,(622,354),'PLAYSTATION INPUT',19,C['muted'],True,display=True); text(d,(1174,354),'XBOX SERIES X|S',19,C['muted'],True,display=True)
rows=[('Cross (X)','a','A'),('Circle','b','B'),('Square','x','X'),('Triangle','y','Y'),('L1','lb','LB'),('R1','rb','RB'),('L2 / R2',None,'LT / RT'),('D-Pad','dpad','D-Pad'),('Start','menu','Menu'),('Select','view','View')]
for i,(source,sprite,label) in enumerate(rows):
    y=390+i*50; panel(d,(600,y,1780,y+48),C['elev'],C['border'],6,1)
    text(d,(624,y+10),source,22,C['primary'])
    if sprite: icon(d,sprite,1172,y+5,36)
    text(d,(1220,y+10),label,22,C['gold'],True)
text(d,(600,914),'Menu controls follow the same mapping: LB/RB switch tabs; B goes back.',20,C['muted'])
save(im,'install-guide-1920x1080.png')

# 3. Browser
im=bg(); header(im,2); d=ImageDraw.Draw(im)
panel(d,(96,220,1824,940)); text(d,(128,240),'USB & STORAGE FOLDER BROWSER',30,C['primary'],True)
fitted(d,(128,300),r'E:\Games\Demon Souls - Remastered',1060,23,C['muted'],False,True)
panel(d,(1252,244,1788,294),C['elev'],C['green'],18,2); text(d,(1274,256),'VALID ELF  •  7F 45 4C 46',21,C['green'],True)
text(d,(128,346),r'Image: E:\Games\Demon Souls - Remastered\PS3_GAME\USRDIR\EBOOT.elf',20,C['muted'],False,True)
folders=[('..','Parent folder'),('Archive 2022','folder'),('Demon Souls - Remastered','selected game folder'),('JRPG Collection','folder'),('PS3 Backups','folder'),('Racing Collection','folder'),('Unsorted discs','folder')]
for i,(name,meta) in enumerate(folders):
 y=382+i*66; sel=i==2
 panel(d,(124,y,1788,y+54),C['goldsoft'] if sel else C['surface'],C['gold'] if sel else C['border'],6,2 if sel else 1)
 text(d,(148,y+12),name,24,C['primary'],sel)
 icon(d,'b' if i==0 else 'a',1510,y+9,34); text(d,(1552,y+14),'UP' if i==0 else 'ENTER',18,C['gold'] if sel else C['muted'],True)
text(d,(128,882),'Choose any folder. Validation is informational; folder names are not required.',21,C['muted'])
save(im,'usb-browser-1920x1080.png')

# 4. Options / Settings
im=bg(); header(im,3); d=ImageDraw.Draw(im)
panel(d,(96,220,940,940)); panel(d,(960,220,1824,940))
text(d,(124,236),'DISPLAY  /  AUDIO',27,C['gold'],True,display=True); text(d,(988,236),'CONTROLLER  /  STORAGE',27,C['gold'],True,display=True)
text(d,(124,264),"Demon's Souls start point: Balanced rendering / synchronized output",16,C['muted'])
text(d,(988,264),'Suggested start: 24% deadzone  /  100% camera  /  rumble on',16,C['muted'])
left=[('Performance Preset','Balanced'),('Output Resolution','1920 x 1080'),('VSync','On (UWP fixed)'),('Frame Pacing','Synchronized to Xbox display'),('Sharpness','Renderer-controlled on UWP'),('Aspect Ratio','Auto (HDMI-managed)'),('Safe Mode Next Boot','Off'),('Master Volume','Use Xbox system audio controls'),('Mute','Off')]
right=[('Stick Deadzone','24%'),('Camera Sensitivity','100%'),('Invert Y','Off'),('Invert X','Off'),('Rumble Intensity','100%'),('Current Game Folder',r'E:\Games\Demon Souls - Remastered'),('Clear Saved Path','Press A to clear'),('Save Data Path',r'LocalState\hdd0\home\00000001\savedata')]
for i,(label,val) in enumerate(left):
 y=286+i*70; sel=i==0
 if sel: panel(d,(112,y,924,y+58),C['goldsoft'],C['gold'],7,2)
 elif i in (7,): d.line((112,y-8,924,y-8),fill=C['border'],width=1)
 text(d,(134,y+12),label,22,C['primary'],sel); fitted(d,(498,y+12),val,404,19,C['gold'] if sel else C['muted'],True)
for i,(label,val) in enumerate(right):
 y=286+i*78; sel=i==0
 if sel: panel(d,(976,y,1808,y+64),C['goldsoft'],C['gold'],7,2)
 elif i in (0,5): d.line((976,y-8,1808,y-8),fill=C['border'],width=1)
 text(d,(998,y+15),label,21,C['primary'],sel); fitted(d,(1350,y+15),val,440,18,C['gold'] if sel else C['muted'],True, i in (5,7))
save(im,'options-settings-1920x1080.png')

# 5. Debug / System & Logs
im=bg(); header(im,4); d=ImageDraw.Draw(im)
panel(d,(96,220,1000,940)); panel(d,(1040,220,1824,940),C['surface'],C['gold'],6,2)
text(d,(124,242),'System',30,C['primary'],True,display=True)
rows=['Console        Xbox Series X','D3D12 adapter  AMD Custom GPU','Output         1920 x 1080 @ 60 Hz','RAM budget     5120 MiB','Safe-mode crash counter  0','Boot log       LocalState\\ds_boot.log']
for i,r in enumerate(rows): text(d,(124,296+i*40),r,19,C['primary'] if i<4 else C['muted'],False,i==5)
text(d,(124,570),'Debug Controls',27,C['gold'],True,display=True)
controls=[('Verbose Logging','OFF'),('Force Safe Mode on next boot','OFF'),('Flush / Export Logs','Y  EXPORT TO LocalState\\ds_boot_export.log')]
for i,(a,b) in enumerate(controls):
 y=612+i*78
 if i==0: panel(d,(120,y,976,y+60),C['goldsoft'],C['gold'],7,2)
 text(d,(144,y+17),a,20,C['primary'],i==0); fitted(d,(564,y+18),b,394,16,C['gold'] if i==2 else C['muted'],True)
text(d,(1064,236),'ds_boot.log, last 40 lines',25,C['primary'],True,display=True)
logs=['=== BOOT SESSION START ===','ds_boot: Initialize (no CoreWindow yet)','ds_boot: hardware tier = Xbox Series X','ds_boot: PLM handlers registered','ds_boot: Load','ds_boot: scan -- READY, 1 root(s), 1 game image','ds_boot: D3D12 backend up at 1920x1080','ds_boot: UI overlay up on AMD Custom GPU','ds_boot: custom game folder selected','ds_boot: EBOOT candidate ... magic 7F 45 4C 46 (ELF)','ds_boot: output mode 1920x1080 @ 60 Hz','ds_boot: boot guard healthy; safe mode disabled']
for i,line in enumerate(logs):
 y=286+i*43
 color=C['red'] if 'ERROR' in line or 'failed' in line else C['gold'] if 'WARN' in line or 'SAFE' in line else C['muted']
 fitted(d,(1064,y),line,700,17,color,False,True)
save(im,'debug-system-logs-1920x1080.png')

# Contact sheet: five distinct previews, unique titles, no header collisions.
from PIL import ImageDraw
files=[('HOME','home-1920x1080.png'),('INSTALL GUIDE','install-guide-1920x1080.png'),('USB FOLDER BROWSER','usb-browser-1920x1080.png'),('OPTIONS / SETTINGS','options-settings-1920x1080.png'),('DEBUG / SYSTEM & LOGS','debug-system-logs-1920x1080.png')]
thumb_w,thumb_h=620,349; gap=26; margin=28; title_h=54; cell_h=title_h+thumb_h+22
sheet=Image.new('RGB',(margin*2+thumb_w*3+gap*2,margin*2+cell_h*2+gap),(14,16,20)); sd=ImageDraw.Draw(sheet)
for i,(title,name) in enumerate(files):
    row,col=divmod(i,3)
    if row==1: col+=0  # keep the two bottom previews left-aligned for an orderly grid
    x=margin+col*(thumb_w+gap); y=margin+row*(cell_h+gap)
    sd.text((x,y+7),title,font=font(24,True,display=True),fill=C['gold'])
    shot=Image.open(OUT/name).convert('RGB').resize((thumb_w,thumb_h),Image.Resampling.LANCZOS)
    sheet.paste(shot,(x,y+title_h))
sheet.save(OUT/'contact-sheet.png',optimize=True)
