package org.nx2a.rise;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.FileWriter;
import java.io.IOException;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** KEY=VALUE files of the files folder. settings.txt is the pause menu's (front_android.cumul.c settings_load / settings_save: overlay, rumble, docked, fps,
 *  framegen, rate, lowlat, volume, ui=...), read by the game when the player enters; launcher.txt holds what only the launcher uses. env.txt is the profile:
 *  the defaults the settings stand over. A save keeps every line it does not set, in its place. */
final class Prefs {
    final File file; final Map<String, String> map = new LinkedHashMap<>(); final List<String> lines = new ArrayList<>();
    Prefs(File f) { file = f; read(); }
    void read() {
        map.clear(); lines.clear();
        try (BufferedReader r = new BufferedReader(new FileReader(file))) {
            for (String l; (l = r.readLine()) != null; ) { lines.add(l); int e = l.indexOf('='); if (e > 0 && !l.startsWith("#") && !l.startsWith("ui=")) map.put(l.substring(0, e).trim(), l.substring(e + 1).trim()); }
        } catch (IOException ignored) { }
    }
    String get(String k, String d) { String v = map.get(k); return v == null || v.isEmpty() ? d : v; }
    int geti(String k, int d) { try { return Integer.parseInt(get(k, "" + d)); } catch (NumberFormatException e) { return d; } }
    void set(String k, String v) {
        map.put(k, v); boolean done = false;
        for (int i = 0; i < lines.size(); i++) if (lines.get(i).startsWith(k + "=")) { lines.set(i, k + "=" + v); done = true; break; }
        if (!done) lines.add(k + "=" + v);
        File tmp = new File(file.getPath() + ".new");
        try (FileWriter w = new FileWriter(tmp)) { for (String l : lines) w.write(l + "\n"); } catch (IOException e) { return; }
        if (!tmp.renameTo(file)) tmp.delete();
    }
    void set(String k, int v) { set(k, Integer.toString(v)); }
}
