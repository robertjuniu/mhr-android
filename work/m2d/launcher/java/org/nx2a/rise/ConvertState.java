package org.nx2a.rise;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** Persistent checkpoint state for on-device game conversion (files/convert/state.txt).
 *  Atomic writes (.tmp -> rename) guarantee clean recovery if the app is killed mid-conversion. */
final class ConvertState {
    static final String IDLE = "IDLE", RUNNING = "RUNNING", PAUSED = "PAUSED", DONE = "DONE", ERROR = "ERROR";
    static final String MODE_REAL = "REAL";

    String status = IDLE;
    String mode = MODE_REAL;
    int stage = 1;            // 1 = extract, 2 = patch, 3 = shaders
    int stagePm = 0;          // 0..1000 within current stage
    int overallPm = 0;        // 0..1000 overall
    long done = 0, total = 0, rate = 0;
    boolean romfsReady = false;
    boolean extractDone = false, patchDone = false, shadersDone = false;
    String detail = "";
    String error = "";
    final List<String> uris = new ArrayList<>();

    static File stateFile(File ext) { return new File(ext, "convert/state.txt"); }

    static synchronized ConvertState load(File ext) {
        ConvertState s = new ConvertState();
        File f = stateFile(ext);
        if (!f.isFile()) return s;
        try {
            for (String ln : Files.readAllLines(f.toPath(), StandardCharsets.UTF_8)) {
                int eq = ln.indexOf('=');
                if (eq <= 0) continue;
                String k = ln.substring(0, eq), v = ln.substring(eq + 1);
                switch (k) {
                    case "status": s.status = v; break;
                    case "mode": s.mode = v; break;
                    case "stage": s.stage = parseInt(v, 1); break;
                    case "stagePm": s.stagePm = parseInt(v, 0); break;
                    case "overallPm": s.overallPm = parseInt(v, 0); break;
                    case "done": s.done = parseLong(v, 0); break;
                    case "total": s.total = parseLong(v, 0); break;
                    case "rate": s.rate = parseLong(v, 0); break;
                    case "romfsReady": s.romfsReady = "1".equals(v); break;
                    case "extractDone": s.extractDone = "1".equals(v); break;
                    case "patchDone": s.patchDone = "1".equals(v); break;
                    case "shadersDone": s.shadersDone = "1".equals(v); break;
                    case "detail": s.detail = v; break;
                    case "error": s.error = v; break;
                    case "uri": if (!v.isEmpty()) s.uris.add(v); break;
                }
            }
        } catch (IOException ignored) { }
        return s;
    }

    synchronized void save(File ext) {
        File f = stateFile(ext);
        File dir = f.getParentFile();
        if (dir != null) dir.mkdirs();
        StringBuilder sb = new StringBuilder(512);
        sb.append("status=").append(clean(status)).append('\n');
        sb.append("mode=").append(clean(mode)).append('\n');
        sb.append("stage=").append(stage).append('\n');
        sb.append("stagePm=").append(stagePm).append('\n');
        sb.append("overallPm=").append(overallPm).append('\n');
        sb.append("done=").append(done).append('\n');
        sb.append("total=").append(total).append('\n');
        sb.append("rate=").append(rate).append('\n');
        sb.append("romfsReady=").append(romfsReady ? '1' : '0').append('\n');
        sb.append("extractDone=").append(extractDone ? '1' : '0').append('\n');
        sb.append("patchDone=").append(patchDone ? '1' : '0').append('\n');
        sb.append("shadersDone=").append(shadersDone ? '1' : '0').append('\n');
        sb.append("detail=").append(clean(detail)).append('\n');
        sb.append("error=").append(clean(error)).append('\n');
        for (String u : uris) sb.append("uri=").append(clean(u)).append('\n');
        File tmp = new File(dir, "state.tmp");
        try (FileOutputStream o = new FileOutputStream(tmp)) {
            o.write(sb.toString().getBytes(StandardCharsets.UTF_8));
            o.getFD().sync();
        } catch (IOException ignored) { return; }
        tmp.renameTo(f);
    }

    static void clear(File ext) {
        File f = stateFile(ext);
        if (f.exists()) f.delete();
    }

    /** Overall permille weighting across the 3 stages:
     *  Stage 1 (prepare/map): 0..100 | Stage 2 (patch): 100..220 | Stage 3 (shaders): 220..1000 */
    static int computeOverall(int stage, int stagePm) {
        int pm = Math.max(0, Math.min(1000, stagePm));
        if (stage <= 1) return pm * 100 / 1000;
        if (stage == 2) return 100 + pm * 120 / 1000;
        return 220 + pm * 780 / 1000;
    }

    String stageTitle() {
        if (stage == 1) return Tr.s("Etapa 1/3 · Mapeando dados do jogo", "Step 1/3 · Mapping game data");
        if (stage == 2) return Tr.s("Etapa 2/3 · Preparando módulos nativos", "Step 2/3 · Preparing native modules");
        return Tr.s("Etapa 3/3 · Convertendo shaders Vulkan", "Step 3/3 · Converting Vulkan shaders");
    }

    boolean isInProgress() { return RUNNING.equals(status) || PAUSED.equals(status); }

    ConvertState copy() {
        ConvertState c = new ConvertState();
        c.status = status; c.mode = mode; c.stage = stage; c.stagePm = stagePm; c.overallPm = overallPm;
        c.done = done; c.total = total; c.rate = rate;
        c.romfsReady = romfsReady; c.extractDone = extractDone; c.patchDone = patchDone; c.shadersDone = shadersDone;
        c.detail = detail; c.error = error; c.uris.addAll(uris);
        return c;
    }

    private static String clean(String s) { return s == null ? "" : s.replace('\n', ' ').replace('\r', ' '); }
    private static int parseInt(String s, int def) { try { return Integer.parseInt(s.trim()); } catch (Exception e) { return def; } }
    private static long parseLong(String s, long def) { try { return Long.parseLong(s.trim()); } catch (Exception e) { return def; } }
}
