package org.nx2a.rise;

import android.content.Context;
import android.net.Uri;
import android.util.Log;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** A save exported by Eden (a .zip with the game's save folder: 0100B04011742000/data00-1.bin, data001Slot.bin, SSn_*.bin, or the whole
 *  user/save/0000000000000000/<user>/0100B04011742000/... tree) brought into the port. The files are the game's own, encrypted by the game, so they are used as
 *  they are. Staged into saves/eden-<stamp>/ (the save manager's folder, saves_android.c), then applied by the port's own import (nativeSaveImport →
 *  import_apply: the current save exported first as <stamp>-before-import, the new one copied and swapped in), only when the player confirms */
final class EdenSave {
    static final String TITLE = "0100b04011742000";
    static final long MAX_TOTAL = 64L << 20; static final int MAX_FILES = 256;
    final File saves;
    volatile String staged, info;   // the staged folder's name, and what the row shows

    EdenSave(File ext) { saves = new File(ext, "saves"); }

    /** → the message for the player; on success the folder is staged (staged != null) */
    String stage(Context ctx, Uri uri) {
        String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date()), name = "zip-" + stamp;
        File part = new File(saves, "." + name + ".part"), fin = new File(saves, name);
        Drivers.delete(part); if (!part.mkdirs()) return Tr.s("Não foi possível criar a pasta do save", "Could not create the save folder");
        String root = null; int files = 0; long total = 0; boolean known = false;
        try (InputStream raw = ctx.getContentResolver().openInputStream(uri); ZipInputStream z = new ZipInputStream(raw)) {
            for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                String p = e.getName().replace('\\', '/'), lower = p.toLowerCase(Locale.ROOT);
                int at = (lower.startsWith(TITLE + "/") ? 0 : lower.indexOf("/" + TITLE + "/") + 1);
                if (at == 0 && !lower.startsWith(TITLE + "/")) continue;   // not under the game's folder
                String base = p.substring(0, at + TITLE.length()), rel = p.substring(at + TITLE.length() + 1);
                if (root == null) root = base; else if (!root.equals(base)) { Drivers.delete(part); return Tr.s("O .zip tem mais de um save do jogo: exporte só um", "The .zip holds more than one save of the game: export just one"); }
                if (e.isDirectory() || rel.isEmpty()) continue;
                for (String seg : rel.split("/")) if (seg.isEmpty() || seg.equals(".") || seg.equals("..") || seg.length() > 128) { Drivers.delete(part); return Tr.s("Caminho inválido no .zip", "Invalid path in the .zip"); }
                if (++files > MAX_FILES) { Drivers.delete(part); return Tr.s("Arquivos demais no .zip", "Too many files in the .zip"); }
                File out = new File(part, rel); File dir = out.getParentFile(); if (dir != null && !dir.isDirectory() && !dir.mkdirs()) throw new IOException("mkdir");
                if (!out.getCanonicalPath().startsWith(part.getCanonicalPath() + File.separator)) { Drivers.delete(part); return Tr.s("Caminho inválido no .zip", "Invalid path in the .zip"); }
                byte[] buf = new byte[1 << 16];
                try (FileOutputStream f = new FileOutputStream(out)) { for (int k; (k = z.read(buf)) > 0; ) { total += k; if (total > MAX_TOTAL) throw new IOException("too big"); f.write(buf, 0, k); } }
                String n = out.getName(); known |= n.equals("data00-1.bin") || n.equals("data001Slot.bin");
            }
        } catch (IOException | RuntimeException ex) { Drivers.delete(part); Log.w(GameAssets.TAG, "Eden save: " + ex); return total > MAX_TOTAL ? Tr.s("O .zip é grande demais para um save", "The .zip is too big for a save") : Tr.s("Não foi possível ler esse .zip", "Could not read this .zip"); }
        if (root == null || files == 0) { Drivers.delete(part); return Tr.s("Esse .zip não tem o save do Monster Hunter Rise (pasta 0100B04011742000)", "This .zip has no Monster Hunter Rise save (folder 0100B04011742000)"); }
        if (!known) { Drivers.delete(part); return Tr.s("Esse .zip não parece um save do Rise (sem data00-1.bin nem data001Slot.bin)", "This .zip does not look like a Rise save (no data00-1.bin or data001Slot.bin)"); }
        if (staged != null) Drivers.delete(new File(saves, staged));   // a save staged before and not applied
        if (!part.renameTo(fin)) { Drivers.delete(part); return Tr.s("Não foi possível guardar o save", "Could not store the save"); }
        staged = name; info = String.format(Tr.num(), Tr.s("%d arquivos, %.1f MB, pronto para aplicar", "%d files, %.1f MB, ready to apply"), files, total / 1048576.0);
        Log.i(GameAssets.TAG, "Eden save staged: " + name + ", " + files + " files, " + total + " bytes");
        return Tr.s("Save lido. Toque em Aplicar para usá-lo: o save atual vai para um backup", "Save read. Tap Apply to use it: the current save goes to a backup");
    }

    /** the port's import, now (the game has not started): → the message for the player */
    String apply() {
        if (staged == null) return null;
        int r = LauncherActivity.nativeSaveImport(staged);
        if (r == -2) return Tr.s("Feche o jogo antes de importar um save", "Close the game before importing a save");
        String res = read(new File(saves, "result.txt")), bk = field(res, "backup");
        boolean ok = r == 0 && "ok".equals(field(res, "result"));
        Log.i(GameAssets.TAG, "Eden save import: " + (ok ? "ok" : "failed") + " (" + res.replace('\n', ' ') + ")");
        if (!ok) { info = null; String err = field(res, "error"); return Tr.s("O save não foi importado", "The save was not imported") + (err != null ? ": " + err : ""); }
        info = (bk != null && !bk.isEmpty()) ? Tr.s("Importado. Backup do anterior: saves/", "Imported. The previous one: saves/") + bk : Tr.s("Importado", "Imported");
        staged = null;
        return Tr.s("Save importado", "Save imported");
    }
    private static String read(File f) {
        try (FileInputStream in = new FileInputStream(f)) { byte[] b = new byte[4096]; int n = in.read(b); return n > 0 ? new String(b, 0, n, StandardCharsets.UTF_8) : ""; }
        catch (IOException e) { return ""; }
    }
    private static String field(String s, String k) { for (String l : s.split("\n")) if (l.startsWith(k + "=")) return l.substring(k.length() + 1).trim(); return null; }
}
