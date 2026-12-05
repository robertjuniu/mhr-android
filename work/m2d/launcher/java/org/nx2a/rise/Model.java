package org.nx2a.rise;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** What the launcher shows and sets: the game the files folder holds, and the settings (settings.txt over env.txt's profile; launcher.txt) */
final class Model {
    static final String PORT = (BuildInfo.RELEASE ? "v" : "ver") + BuildInfo.VERSION;   // the port's version, from the build (launcher_apk.py BuildInfo; own1..own62 before 05/12, ver0.6.2 = own62)
    final File ext, internal; final Prefs settings, launcher, env;
    private Boolean installed; private String detail, version;

    Model(File ext, File internal) {
        this.ext = ext; this.internal = internal;
        settings = new Prefs(new File(ext, "settings.txt")); launcher = new Prefs(new File(ext, "launcher.txt")); env = new Prefs(new File(ext, "env.txt"));
        String l = launcher.get("lang", ""); if (!l.isEmpty()) Tr.en = l.equals("en");
    }
    File romfs() { return new File(env.get("DM_ROMFS", new File(ext, "RomFS").getPath())); }
    File vmap() { return new File(ext, "romfs.vmap"); }
    File vmapKeys() { return new File(internal, "keys/vmap.keys"); }
    File vmapSources() { return new File(ext, "vmap_sources.txt"); }
    File shaders() { return new File(env.get("DM_VK_SHADERS", new File(ext, "shaders.dmsv").getPath())); }
    File mods() { return new File(ext, "mods/main.patched.bin"); }

    boolean hasDiskRomfs() { return new File(romfs(), "re_chunk_000.pak").isFile(); }
    boolean hasVmap() { return vmap().isFile() && vmapKeys().isFile() && vmapSources().isFile(); }
    boolean hasRomfs() { return hasDiskRomfs() || hasVmap(); }
    boolean vmapActive() { return !hasDiskRomfs() && hasVmap() && LauncherActivity.nativeVmapTotalBytes() > 0; }
    boolean romfsReadyNow() { return hasDiskRomfs() || vmapActive(); }

    List<String> readVmapSourceUris() {
        List<String> out = new ArrayList<>();
        File f = vmapSources();
        if (!f.isFile()) return out;
        try {
            for (String ln : Files.readAllLines(f.toPath(), StandardCharsets.UTF_8)) {
                String t = ln.trim();
                if (!t.isEmpty()) out.add(t);
            }
        } catch (IOException ignored) { }
        return out;
    }

    void writeVmapSourceUris(List<String> uris) {
        File f = vmapSources();
        File tmp = new File(ext, "vmap_sources.tmp");
        StringBuilder sb = new StringBuilder();
        for (String u : uris) if (u != null && !u.trim().isEmpty()) sb.append(u.trim()).append('\n');
        try (FileOutputStream o = new FileOutputStream(tmp)) {
            o.write(sb.toString().getBytes(StandardCharsets.UTF_8));
            o.getFD().sync();
        } catch (IOException ignored) { return; }
        tmp.renameTo(f);
    }

    /** the RomFS (extracted or direct XCI/NSP vmap), the rewritten modules and the translated shaders: what the host needs to start the game */
    boolean installed() {
        if (installed == null) installed = hasRomfs() && mods().isFile() && shaders().isFile();
        return installed;
    }
    void refresh() { installed = null; detail = null; version = null; }
    String gameVersion() {
        if (version == null) {
            version = "?";
            try { String j = new String(Files.readAllBytes(new File(ext, "nx2a-data.json").toPath()), StandardCharsets.UTF_8);
                  Matcher m = Pattern.compile("\"display\"\\s*:\\s*\"([^\"]+)\"").matcher(j); if (m.find()) version = m.group(1); } catch (Exception ignored) { }
        }
        return version;
    }
    String installedDetail() {
        if (detail != null) return detail;
        boolean diskRom = hasDiskRomfs();
        File[] fs = diskRom ? romfs().listFiles() : null; long bytes = 0; int paks = 0;
        if (fs != null) for (File f : fs) if (f.getName().endsWith(".pak")) { paks++; bytes += f.length(); }
        long vbytes = !diskRom && hasVmap() ? LauncherActivity.nativeVmapTotalBytes() : 0;
        File[] aoc = new File(env.get("DM_AOC_DIR", new File(ext, "aoc").getPath())).listFiles(File::isDirectory);
        StringBuilder s = new StringBuilder();
        if (installed()) {
            s.append(gameName()).append(Tr.s(" · versão ", " · version ")).append(gameVersion()).append('\n');
            if (diskRom) {
                s.append(Tr.s("Dados do jogo: ", "Game data: ")).append(gb(bytes));
            } else if (vbytes > 0) {
                s.append(Tr.s("Dados do jogo: ", "Game data: ")).append(gb(vbytes)).append(Tr.s(" (leitura direta)", " (direct read)"));
            } else {
                s.append(Tr.s("Arquivo XCI/NSP não encontrado (selecione novamente)", "XCI/NSP file missing (select again)"));
            }
            s.append(" · Shaders: ").append(gb(shaders().length())).append('\n');
            s.append(aoc != null ? aoc.length : 0).append(Tr.s(" conteúdos adicionais (DLC)", " add-on contents (DLC)")).append('\n');
        } else {
            StringBuilder miss = new StringBuilder();
            if (!hasRomfs()) miss.append(Tr.s("dados do jogo", "game data"));
            if (!shaders().isFile()) miss.append(miss.length() > 0 ? " · " : "").append("shaders");
            if (!mods().isFile()) miss.append(miss.length() > 0 ? " · " : "").append(Tr.s("módulos do jogo", "game modules"));
            s.append(Tr.s("Faltam: ", "Missing: ")).append(miss).append('\n');
        }
        s.append(Tr.s("Espaço livre no aparelho: ", "Free space on this device: ")).append(gb(ext.getUsableSpace()));
        return detail = s.toString();
    }
    String gameName() {
        try { String j = new String(Files.readAllBytes(new File(ext, "nx2a-data.json").toPath()), StandardCharsets.UTF_8);
              Matcher m = Pattern.compile("\"name\"\\s*:\\s*\"([^\"]+)\"").matcher(j); if (m.find()) return m.group(1); } catch (Exception ignored) { }
        return "Monster Hunter Rise";
    }
    static String gb(long b) { return String.format(Tr.num(), "%.1f GB", b / 1073741824.0); }

    File keys() { return new File(internal, "keys/prod.keys"); }
    boolean keysPresent() { return keys().isFile(); }

    // ---- settings.txt (the game reads it when the player enters), with env.txt's values as the defaults ----
    boolean docked() { return settings.geti("docked", env.geti("DM_OPMODE", 0)) != 0; }
    void setDocked(boolean v) { settings.set("docked", v ? 1 : 0); }
    boolean framegen() { return settings.geti("framegen", env.geti("DM_FG", 0) > 0 ? 1 : 0) != 0; }
    void setFramegen(boolean v) { settings.set("framegen", v ? 1 : 0); }
    int rate() { return framegen() ? 30 : settings.geti("rate", env.geti("DM_FPS_PIN", 60) == 30 ? 30 : 60); }
    void setRate(int v) { settings.set("rate", v); }
    boolean lowlat() { return settings.geti("lowlat", env.geti("DM_VK_PRESENT_WAIT", 1) != 0 ? 1 : 0) != 0; }
    void setLowlat(boolean v) { settings.set("lowlat", v ? 1 : 0); }
    boolean fps() { return settings.geti("fps", 0) != 0; }
    void setFps(boolean v) { settings.set("fps", v ? 1 : 0); }
    int volume() { return Math.max(0, Math.min(100, settings.geti("volume", 100))); }
    void setVolume(int v) { settings.set("volume", v); }
    boolean rumble() { return settings.geti("rumble", 1) != 0; }
    void setRumble(boolean v) { settings.set("rumble", v ? 1 : 0); }
    boolean overlay() { return settings.geti("overlay", 1) != 0; }
    void setOverlay(boolean v) { settings.set("overlay", v ? 1 : 0); }
    private int envPct(String k, int def) {
        String s = env.get(k, "");
        if (s.isEmpty()) return def;
        try { return Math.max(50, Math.min(100, (int) Math.round(Double.parseDouble(s) * 100.0))); }
        catch (NumberFormatException e) { return def; }
    }
    boolean reAo() { return settings.geti("re_ao", env.geti("DM_RE_AO", 1)) != 0; }
    void setReAo(boolean v) { settings.set("re_ao", v ? 1 : 0); }
    boolean reDynShadow() { return settings.geti("re_dynshadow", env.geti("DM_RE_DYNSHADOW", 1)) != 0; }
    void setReDynShadow(boolean v) { settings.set("re_dynshadow", v ? 1 : 0); }
    boolean reSway() { return settings.geti("re_sway", env.geti("DM_RE_SWAY", 1)) != 0; }
    void setReSway(boolean v) { settings.set("re_sway", v ? 1 : 0); }
    int reDrawDist() { return settings.geti("re_drawdist", envPct("DM_RE_DRAWDIST", 100)); }
    void setReDrawDist(int pct) { settings.set("re_drawdist", pct); }
    int reLod() { return settings.geti("re_lod", envPct("DM_RE_LOD", 100)); }
    void setReLod(int pct) { settings.set("re_lod", pct); }
    int reEffects() { return settings.geti("re_effects", env.geti("DM_RE_EFFECTS", 0)); }
    void setReEffects(int v) { settings.set("re_effects", v); }
    // launcher.txt
    boolean pin() { return launcher.geti("pin", 0) != 0; }
    void setPin(boolean v) { launcher.set("pin", v ? 1 : 0); }
    void setLang(String l) { launcher.set("lang", l); Tr.en = l.equals("en"); detail = null; }
}
