"""The Rise APK's manifest and resources again, plus android.game_mode_config (res/xml/game_mode_config.xml): the game says it supports Android's
performance and battery game modes, so the game dashboard / Gaming Hub can put it in performance mode (Android 13+ GameManager; before, only
"standard" and "custom" were offered). Downscaling and the FPS override stay off: the resolution and the frame rate are the port's.
apply(api, entries) -> entries, with api the globals of dm/android/apk/mkapk.py (axml, rchunk, string_pool, ATTR_IDS ...)."""
import struct
from pathlib import Path
import launcher_apk   # the launcher: LauncherActivity (classes.dex) and its text; the theme is @android:style/Theme.Black.NoTitleBar.Fullscreen (no white flash)

XML_ID = 0x7f020000   # xml/game_mode_config: type 2 of the package (type 1 is drawable: icon, icon_fg, icon_bg)
GAME_ATTRS = {'resource': 0x01010025, 'launchMode': 0x0101001d, 'foregroundServiceType': 0x01010599,
              'supportsBatteryGameMode': 0x01010656, 'supportsPerformanceGameMode': 0x01010657, 'allowGameAngleDriver': 0x01010658,
              'allowGameDownscaling': 0x01010659, 'allowGameFpsOverride': 0x0101065a, 'allowBackup': 0x01010280}   # android-36 public-final.xml

def manifest(release=False, ext_romfs=False, version="0.0.0"):   # as the installed APK's (aapt2 dump xmltree), with the game mode meta-data in <application>
    perms = [
        ('uses-permission', [(True, 'name', 'android.permission.VIBRATE')], []),
        ('uses-permission', [(True, 'name', 'android.permission.FOREGROUND_SERVICE')], []),
        ('uses-permission', [(True, 'name', 'android.permission.FOREGROUND_SERVICE_DATA_SYNC')], []),
        ('uses-permission', [(True, 'name', 'android.permission.POST_NOTIFICATIONS')], []),
        ('uses-permission', [(True, 'name', 'android.permission.WAKE_LOCK')], []),
    ]
    if ext_romfs:   # Audit A4: only needed when DM_ROMFS points outside Android/data/<pkg>/files (SAF picker needs no permission)
        perms.append(('uses-permission', [(True, 'name', 'android.permission.MANAGE_EXTERNAL_STORAGE')], []))
    perms.append(('uses-permission', [(True, 'name', 'android.permission.READ_EXTERNAL_STORAGE'), (True, 'maxSdkVersion', 29)], []))
    return ('manifest', [(True, 'versionCode', version_code(version) if release else 2228225), (True, 'versionName', version), (False, 'package', 'org.nx2a.rise.m1b')], [
        ('uses-sdk', [(True, 'minSdkVersion', 29), (True, 'targetSdkVersion', 36)], []),
        *perms,
        ('application', [(True, 'label', 'MHR Android'), (True, 'icon', ('ref', 0x7f010000)), (True, 'hasCode', True), (True, 'debuggable', not release),
                         (True, 'allowBackup', False),   # Android's backup (Google Drive, phone-to-phone) would copy files/keys/prod.keys and vmap.keys off the device

                         (True, 'isGame', True), (True, 'extractNativeLibs', True), (True, 'appCategory', 0), (True, 'requestLegacyExternalStorage', True),
                         (True, 'enableOnBackInvokedCallback', False)], [
            ('meta-data', [(True, 'name', 'android.game_mode_config'), (True, 'resource', ('ref', XML_ID))], []),
            ('service', [(True, 'name', 'org.nx2a.rise.ConvertService'), (True, 'exported', False), (True, 'foregroundServiceType', ('hex', 0x1))], []),
            ('activity', [(True, 'name', launcher_apk.ACTIVITY), (True, 'theme', ('ref', 0x0103000A)), (True, 'exported', True), (True, 'launchMode', 1), (True, 'screenOrientation', 6), (True, 'configChanges', ('hex', 0x50007fff))], [
                ('meta-data', [(True, 'name', 'android.app.lib_name'), (True, 'value', 'dmhost')], []),
                ('intent-filter', [], [
                    ('action', [(True, 'name', 'android.intent.action.MAIN')], []),
                    ('category', [(True, 'name', 'android.intent.category.LAUNCHER')], [])])])])])

GAME_MODE_CONFIG = ('game-mode-config', [(True, 'supportsPerformanceGameMode', True), (True, 'supportsBatteryGameMode', True), (True, 'allowGameAngleDriver', False),
                                         (True, 'allowGameDownscaling', False), (True, 'allowGameFpsOverride', False)], [])

def res_table(api):   # mkapk's drawable table (same three icons, same configs) and a second type, xml, with one default-config entry
    rchunk, string_pool, T_STRING = api['rchunk'], api['string_pool'], api['T_STRING']
    NODPI, ANYDPI = api['NODPI'], api['ANYDPI_V26']; ANY = struct.pack('<I', 64) + b'\0' * 60
    drawables = [('icon', [(NODPI, 'res/drawable-nodpi-v4/icon.png'), (ANYDPI, 'res/drawable-anydpi-v26/icon.xml')]),
                 ('icon_fg', [(NODPI, 'res/drawable-nodpi-v4/icon_fg.png')]), ('icon_bg', [(NODPI, 'res/drawable-nodpi-v4/icon_bg.png')])]
    xmls = [('game_mode_config', 'res/xml/game_mode_config.xml')]
    paths = [p for _, f in drawables for _, p in f] + [p for _, p in xmls]
    types, keys = string_pool(['drawable', 'xml']), string_pool([n for n, _ in drawables] + [n for n, _ in xmls])
    body = rchunk(0x0202, 16, struct.pack('<BBHI', 1, 0, 0, len(drawables)), b''.join(struct.pack('<I', 0x0500 if len(f) > 1 else 0) for _, f in drawables))
    for config in dict.fromkeys(c for _, f in drawables for c, _ in f):
        offs, ent = [], b''
        for i, (_, f) in enumerate(drawables):
            p = dict(f).get(config)
            if p is None: offs.append(0xffffffff); continue
            offs.append(len(ent)); ent += struct.pack('<HHI', 8, 0, i) + struct.pack('<HBBI', 8, 0, T_STRING, paths.index(p))
        body += rchunk(0x0201, 84, struct.pack('<BBHII', 1, 0, 0, len(drawables), 84 + 4 * len(drawables)) + config, b''.join(struct.pack('<I', o) for o in offs) + ent)
    body += rchunk(0x0202, 16, struct.pack('<BBHI', 2, 0, 0, len(xmls)), b''.join(struct.pack('<I', 0) for _ in xmls))
    ent = b''.join(struct.pack('<HHI', 8, 0, len(drawables) + i) + struct.pack('<HBBI', 8, 0, T_STRING, paths.index(p)) for i, (_, p) in enumerate(xmls))
    body += rchunk(0x0201, 84, struct.pack('<BBHII', 2, 0, 0, len(xmls), 84 + 4 * len(xmls)) + ANY, b''.join(struct.pack('<I', 16 * i) for i in range(len(xmls))) + ent)
    name = 'org.nx2a.rise.m1b'.encode('utf-16-le')[:254].ljust(256, b'\0')
    pkg = rchunk(0x0200, 288, struct.pack('<I', 0x7f) + name + struct.pack('<IIIII', 288, 2, 288 + len(types), len(drawables) + len(xmls), 0), types + keys + body)
    return rchunk(0x0002, 12, struct.pack('<I', 1), string_pool(paths) + pkg)

def version_code(v):   # 0.1.0 -> 100: releases count from 1 up (the developer builds keep 2228225, the code the phone has had since M1B)
    a, b, c = (int(x) for x in v.split(".")); return a * 10000 + b * 100 + c

def apply(api, entries, release=False, ext_romfs=False, version="0.0.0"):
    w = Path(__file__).resolve().parent
    api['ATTR_IDS'].update(GAME_ATTRS); api['ATTR_IDS']['theme'] = 0x01010000
    new = {'AndroidManifest.xml': api['axml'](manifest(release=release, ext_romfs=ext_romfs, version=version)), 'resources.arsc': res_table(api)}
    # Audit A1: replace the porter's game-ripped icons with our original neutral adaptive icons (zero game art in APK)
    icons = w / 'launcher/icons'
    for fn in ('icon.png', 'icon_fg.png', 'icon_bg.png'):
        p = icons / fn
        assert p.exists(), f'missing original icon {p}: run launcher/make_icons.py'
        new[f'res/drawable-nodpi-v4/{fn}'] = p.read_bytes()
    out = [(n, new.get(n, d), a) for n, d, a in entries]
    out.append(('res/xml/game_mode_config.xml', api['axml'](GAME_MODE_CONFIG), 4))
    out += launcher_apk.entries(w, version, release)
    return out
