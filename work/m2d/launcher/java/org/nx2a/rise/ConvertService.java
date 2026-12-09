package org.nx2a.rise;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.net.Uri;
import android.os.Build;
import android.os.IBinder;
import android.os.ParcelFileDescriptor;
import android.os.PowerManager;
import android.os.SystemClock;
import android.util.Log;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** Background ForegroundService running the 3-stage on-device converter (extract -> patch -> shaders).
 *  Continues converting with a live Android notification when the user leaves the app,
 *  and checkpoints state to disk so killing the app resumes from the exact point where it stopped. */
public final class ConvertService extends Service {
    static final String ACTION_START = "org.nx2a.rise.CONV_START";
    static final String ACTION_RESUME = "org.nx2a.rise.CONV_RESUME";
    static final String ACTION_PAUSE = "org.nx2a.rise.CONV_PAUSE";
    static final String ACTION_CANCEL = "org.nx2a.rise.CONV_CANCEL";
    static final String EXTRA_URIS = "uris";

    private static final String CH_PROGRESS = "nx2a_convert_prog";
    private static final String CH_DONE = "nx2a_convert_done";
    private static final int NOTIF_ID = 4101;
    private static final int NOTIF_DONE_ID = 4102;
    private static final String RUNTIME_VER = "conv-v2-" + Model.PORT;

    interface Listener {
        void onConvertUpdate(ConvertState state, boolean romfsJustReady);
    }

    private static volatile boolean sRunning;
    private static volatile ConvertState sLatest;
    private static volatile Listener sListener;

    static boolean isRunning() { return sRunning; }
    static ConvertState latest() { return sLatest; }
    static void setListener(Listener l) { sListener = l; }

    private volatile boolean pauseRequested, cancelRequested;
    private volatile Process activeProc;
    private volatile int activePid;
    private Thread worker;
    private PowerManager.WakeLock wakeLock;
    private long lastNotifMs, lastSaveMs;

    static void startReal(Context ctx, List<Uri> uris) {
        ArrayList<String> list = new ArrayList<>();
        for (Uri u : uris) list.add(u.toString());
        Intent i = new Intent(ctx, ConvertService.class).setAction(ACTION_START).putStringArrayListExtra(EXTRA_URIS, list);
        startFg(ctx, i);
    }
    static void resume(Context ctx) { startFg(ctx, new Intent(ctx, ConvertService.class).setAction(ACTION_RESUME)); }
    static void pause(Context ctx) {
        if (!sRunning) return;
        ctx.startService(new Intent(ctx, ConvertService.class).setAction(ACTION_PAUSE));
    }
    static void cancel(Context ctx) {
        if (sRunning) ctx.startService(new Intent(ctx, ConvertService.class).setAction(ACTION_CANCEL));
        else ConvertState.clear(ctx.getExternalFilesDir(null));
    }
    private static void startFg(Context ctx, Intent i) {
        if (Build.VERSION.SDK_INT >= 26) ctx.startForegroundService(i); else ctx.startService(i);
    }

    @Override public IBinder onBind(Intent intent) { return null; }

    @Override public void onCreate() {
        super.onCreate();
        ensureChannels();
    }

    private void killActiveProc() {
        Process p = activeProc;
        if (p != null) p.destroy();
        int pid = activePid;
        if (pid > 0) android.os.Process.sendSignal(pid, 15);
    }

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        String act = intent != null ? intent.getAction() : ACTION_RESUME;
        if (ACTION_PAUSE.equals(act)) {
            pauseRequested = true;
            killActiveProc();
            return START_NOT_STICKY;
        }
        if (ACTION_CANCEL.equals(act)) {
            cancelRequested = true;
            killActiveProc();
            return START_NOT_STICKY;
        }
        if (sRunning) {
            ConvertState cur = sLatest != null ? sLatest : new ConvertState();
            enterForeground(buildProgressNotif(cur));
            return START_NOT_STICKY;
        }

        File ext = getExternalFilesDir(null);
        ConvertState st;
        if (ACTION_START.equals(act)) {
            st = new ConvertState();
            st.mode = ConvertState.MODE_REAL;
            st.status = ConvertState.RUNNING;
            ArrayList<String> uris = intent.getStringArrayListExtra(EXTRA_URIS);
            if (uris != null) st.uris.addAll(uris);
            st.detail = Tr.s("Iniciando preparação...", "Starting setup...");
            st.save(ext);
        } else { // ACTION_RESUME (also handles retry after ERROR)
            st = ConvertState.load(ext);
            boolean canResume = st.isInProgress() || (ConvertState.ERROR.equals(st.status) && !st.uris.isEmpty());
            if (!canResume) {
                enterForeground(buildProgressNotif(st));
                stopForeground(STOP_FOREGROUND_REMOVE);
                stopSelf();
                return START_NOT_STICKY;
            }
            st.status = ConvertState.RUNNING;
            st.error = "";
            st.detail = Tr.s("Retomando preparação...", "Resuming setup...");
            st.save(ext);
        }

        sRunning = true;
        pauseRequested = false;
        cancelRequested = false;
        sLatest = st.copy();
        enterForeground(buildProgressNotif(st));
        notifyUi(st, false);

        PowerManager pm = (PowerManager) getSystemService(POWER_SERVICE);
        if (pm != null) {
            wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "nx2a:convert");
            wakeLock.acquire(35 * 60 * 1000L);
        }

        final ConvertState runState = st;
        worker = new Thread(() -> runWorker(runState), "nx2a-convert");
        worker.start();
        return START_NOT_STICKY;
    }

    private void enterForeground(Notification n) {
        if (Build.VERSION.SDK_INT >= 29) {
            startForeground(NOTIF_ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        } else {
            startForeground(NOTIF_ID, n);
        }
    }

    private void runWorker(ConvertState st) {
        File ext = getExternalFilesDir(null);
        try {
            runRealPipeline(st, ext);
        } catch (Exception ex) {
            Log.e(GameAssets.TAG, "ConvertService failed", ex);
            st.status = ConvertState.ERROR;
            st.error = ex.getMessage() != null ? ex.getMessage() : ex.getClass().getSimpleName();
            st.detail = st.error;
            st.save(ext);
            notifyUi(st, false);
            postFinalNotif(Tr.s("Conversão interrompida", "Conversion failed"), st.error);
        } finally {
            activeProc = null;
            activePid = 0;
            sRunning = false;
            if (wakeLock != null && wakeLock.isHeld()) { try { wakeLock.release(); } catch (Exception ignored) { } }
            stopForeground(STOP_FOREGROUND_REMOVE);
            stopSelf();
        }
    }

    // ---------------- REAL 3-STAGE ON-DEVICE CONVERTER ----------------
    private void runRealPipeline(ConvertState st, File ext) throws Exception {
        File internal = getFilesDir();
        File keys = new File(internal, "keys/prod.keys");
        if (!keys.isFile()) throw new IOException(Tr.s("prod.keys não encontrado. Importe em Configurações → Jogo.", "prod.keys not found. Import it in Settings → Game."));
        if (st.uris.isEmpty()) throw new IOException(Tr.s("Nenhum arquivo XCI/NSP selecionado.", "No XCI/NSP file selected."));

        // Unpack runtime.zip once per APK version
        File convRoot = ensureRuntimeUnpacked(internal, st, ext);
        String libDir = getApplicationInfo().nativeLibraryDir;

        // ---- Stage 1: Extract ExeFS/DLCs + map direct RomFS (LibHac --vmap) ----
        Model model = new Model(ext, internal);
        File vmapFile = model.vmap();
        File vmapKeysFile = model.vmapKeys();
        if (!st.extractDone) {
            st.stage = 1;
            updateProgress(st, ext, st.stagePm, st.done, st.total, st.rate, Tr.s("Abrindo arquivos XCI/NSP...", "Opening XCI/NSP files..."), false);
            List<ParcelFileDescriptor> pfds = new ArrayList<>();
            List<String> fdPaths = new ArrayList<>();
            try {
                int[] keepFds = new int[st.uris.size()];
                for (int k = 0; k < st.uris.size(); k++) {
                    ParcelFileDescriptor pfd = getContentResolver().openFileDescriptor(Uri.parse(st.uris.get(k)), "r");
                    if (pfd == null) throw new IOException(Tr.s("Sem acesso ao arquivo XCI/NSP. Selecione novamente.", "Lost access to XCI/NSP file. Pick it again."));
                    pfds.add(pfd);
                    keepFds[k] = pfd.getFd();
                    fdPaths.add("/proc/self/fd/" + (3 + k));
                }
                List<String> cmd = new ArrayList<>();
                cmd.add(new File(libDir, "libnxconv_host.so").getPath());
                cmd.add(new File(convRoot, "dotnet/nxconv.dll").getPath());
                cmd.add("extract");
                cmd.add(keys.getPath());
                cmd.add(ext.getPath());
                cmd.add("--resume");
                cmd.add("--vmap");
                cmd.add(vmapFile.getPath());
                cmd.add(vmapKeysFile.getPath());
                cmd.add("--");
                cmd.addAll(fdPaths);

                int rc = runSubprocess(cmd, libDir, null, keepFds, st, ext, 1);
                if (handleStop(st, ext)) return;
                if (rc != 0) {
                    String extra = (st.error != null && !st.error.isEmpty()) ? (" " + st.error) : "";
                    throw new IOException(Tr.s("Falha na preparação (código " + rc + "). Verifique prod.keys e XCI/NSP.", "Setup failed (code " + rc + "). Check prod.keys and XCI/NSP.") + extra);
                }
                st.extractDone = true;
                st.romfsReady = true;
                st.stagePm = 1000;
                st.overallPm = ConvertState.computeOverall(1, 1000);
                st.save(ext);
                if (vmapFile.isFile() && vmapKeysFile.isFile()) {
                    model.writeVmapSourceUris(st.uris);
                    LauncherActivity.mountVmapIfNeeded(this);
                } else {
                    LauncherActivity.nativeSetRomfs(new File(ext, "RomFS").getPath());
                }
                notifyUi(st, true);
            } finally {
                for (ParcelFileDescriptor p : pfds) { try { p.close(); } catch (Exception ignored) { } }
            }
        }

        if (handleStop(st, ext)) return;

        // ---- Stage 2: Patch NSO modules (Python 3.14 + Capstone AArch64) ----
        if (!st.patchDone) {
            st.stage = 2;
            updateProgress(st, ext, 0, 0, 3, 0, Tr.s("Preparando módulos (subsdk0, sdk, main)...", "Preparing modules (subsdk0, sdk, main)..."), false);
            List<String> cmd = new ArrayList<>();
            cmd.add(new File(libDir, "libnxpy_host.so").getPath());
            cmd.add(new File(convRoot, "py/scripts/nx_patch_runner.py").getPath());
            cmd.add(new File(ext, "ExeFS").getPath());
            cmd.add(new File(ext, "mods").getPath());
            cmd.add("--resume");

            int rc = runSubprocess(cmd, libDir, new File(convRoot, "py").getPath(), null, st, ext, 2);
            if (handleStop(st, ext)) return;
            if (rc != 0) {
                String extra = (st.error != null && !st.error.isEmpty()) ? (" " + st.error) : "";
                throw new IOException(Tr.s("Falha ao preparar módulos nativos (código " + rc + ").", "Failed preparing native modules (code " + rc + ").") + extra);
            }
            st.patchDone = true;
            st.stagePm = 1000;
            st.overallPm = ConvertState.computeOverall(2, 1000);
            st.save(ext);
            deleteTree(new File(ext, "ExeFS")); // temporary (~133 MB), no longer needed once mods/ is built
            notifyUi(st, false);
        }

        if (handleStop(st, ext)) return;

        // ---- Stage 3: Shaders (SDF scan + Ryujinx.Graphics.Shader + Zstd DMSV + Journal CRC32) ----
        if (!st.shadersDone) {
            st.stage = 3;
            updateProgress(st, ext, st.stagePm, st.done, st.total, 0, Tr.s("Escaneando e convertendo shaders Vulkan...", "Scanning and converting Vulkan shaders..."), false);
            File workDir = new File(ext, "convert/sh_work");
            File outDmsv = new File(ext, "shaders.dmsv");
            boolean useVmap = vmapFile.isFile() && vmapKeysFile.isFile() && !model.hasDiskRomfs();
            List<ParcelFileDescriptor> pfds = new ArrayList<>();
            try {
                List<String> cmd = new ArrayList<>();
                cmd.add(new File(libDir, "libnxconv_host.so").getPath());
                cmd.add(new File(convRoot, "dotnet/nxconv.dll").getPath());
                cmd.add("shaders");
                int[] keepFds = null;
                if (useVmap) {
                    List<String> fdPaths = new ArrayList<>();
                    keepFds = new int[st.uris.size()];
                    for (int k = 0; k < st.uris.size(); k++) {
                        ParcelFileDescriptor pfd = getContentResolver().openFileDescriptor(Uri.parse(st.uris.get(k)), "r");
                        if (pfd == null) throw new IOException(Tr.s("Sem acesso ao arquivo XCI/NSP. Selecione novamente.", "Lost access to XCI/NSP file. Pick it again."));
                        pfds.add(pfd);
                        keepFds[k] = pfd.getFd();
                        fdPaths.add("/proc/self/fd/" + (3 + k));
                    }
                    cmd.add("--vmap");
                    cmd.add(vmapFile.getPath());
                    cmd.add(vmapKeysFile.getPath());
                    cmd.add(workDir.getPath());
                    cmd.add(outDmsv.getPath());
                    cmd.add("--jobs"); cmd.add("6");
                    cmd.add("--resume");
                    cmd.add("--");
                    cmd.addAll(fdPaths);
                } else {
                    cmd.add(new File(ext, "RomFS").getPath());
                    cmd.add(workDir.getPath());
                    cmd.add(outDmsv.getPath());
                    cmd.add("--jobs"); cmd.add("6");
                    cmd.add("--resume");
                }

                int rc = runSubprocess(cmd, libDir, null, keepFds, st, ext, 3);
                if (handleStop(st, ext)) return;
                if (rc != 0) {
                    String extra = (st.error != null && !st.error.isEmpty()) ? (" " + st.error) : "";
                    throw new IOException(Tr.s("Falha na conversão de shaders (código " + rc + ").", "Shader conversion failed (code " + rc + ").") + extra);
                }
                st.shadersDone = true;
                st.stagePm = 1000;
                st.overallPm = 1000;
            } finally {
                for (ParcelFileDescriptor p : pfds) { try { p.close(); } catch (Exception ignored) { } }
            }
        }

        // Write default optimized env.txt if none exists (fresh GitHub user)
        ensureDefaultEnv(ext);
        deleteTree(new File(ext, "convert/sh_work"));

        st.status = ConvertState.DONE;
        st.overallPm = 1000;
        st.detail = Tr.s("Jogo pronto para jogar!", "Game ready to play!");
        st.save(ext);
        notifyUi(st, false);
        postFinalNotif(Tr.s("Monster Hunter Rise pronto!", "Monster Hunter Rise ready!"),
                Tr.s("Conversão concluída. Toque para entrar no jogo.", "Conversion complete. Tap to start playing."));
    }

    private int runSubprocess(List<String> cmd, String libDir, String pyHome, int[] keepFds, ConvertState st, File ext, int stage) throws Exception {
        st.error = "";
        Process p = null;
        int nativePid = 0;
        final InputStream outStream;
        final InputStream errStream;

        if (keepFds != null && keepFds.length > 0) {
            Map<String, String> env = new HashMap<>(System.getenv());
            env.put("LD_LIBRARY_PATH", libDir);
            env.put("NX_NATIVE_LIB_DIR", libDir);
            env.put("DOTNET_SYSTEM_GLOBALIZATION_INVARIANT", "1");
            if (pyHome != null) env.put("NX_PY_HOME", pyHome);
            String[] envp = new String[env.size()];
            int ei = 0;
            for (Map.Entry<String, String> e : env.entrySet()) envp[ei++] = e.getKey() + "=" + e.getValue();
            int[] spawned = LauncherActivity.nativeSpawnWithFds(cmd.toArray(new String[0]), envp, keepFds);
            if (spawned == null || spawned.length < 3) throw new IOException("nativeSpawnWithFds failed");
            nativePid = spawned[0];
            activePid = nativePid;
            outStream = new ParcelFileDescriptor.AutoCloseInputStream(ParcelFileDescriptor.adoptFd(spawned[1]));
            errStream = new ParcelFileDescriptor.AutoCloseInputStream(ParcelFileDescriptor.adoptFd(spawned[2]));
        } else {
            ProcessBuilder pb = new ProcessBuilder(cmd);
            pb.redirectErrorStream(false);
            pb.environment().put("LD_LIBRARY_PATH", libDir);
            pb.environment().put("NX_NATIVE_LIB_DIR", libDir);
            pb.environment().put("DOTNET_SYSTEM_GLOBALIZATION_INVARIANT", "1");
            if (pyHome != null) pb.environment().put("NX_PY_HOME", pyHome);
            p = pb.start();
            activeProc = p;
            outStream = p.getInputStream();
            errStream = p.getErrorStream();
        }

        // Drain stderr in background for diagnostics
        final StringBuilder errBuf = new StringBuilder();
        Thread errT = new Thread(() -> {
            try (BufferedReader r = new BufferedReader(new InputStreamReader(errStream, StandardCharsets.UTF_8))) {
                for (String ln; (ln = r.readLine()) != null;) {
                    Log.w(GameAssets.TAG, "conv[" + stage + "] " + ln);
                    if (ln.contains("[RED]") && errBuf.length() < 400) errBuf.append(ln).append(' ');
                }
            } catch (IOException ignored) { }
        }, "nx2a-conv-err");
        errT.start();

        try (BufferedReader r = new BufferedReader(new InputStreamReader(outStream, StandardCharsets.UTF_8))) {
            for (String ln; (ln = r.readLine()) != null;) {
                if (pauseRequested || cancelRequested) { killActiveProc(); break; }
                if (ln.startsWith("PROG\t")) {
                    String[] parts = ln.split("\t", 7);
                    if (parts.length >= 7) {
                        int pm = parseInt(parts[2], st.stagePm);
                        long done = parseLong(parts[3], 0);
                        long total = parseLong(parts[4], 0);
                        long rate = parseLong(parts[5], 0);
                        String label = parts[6];
                        String pretty = formatDetail(stage, done, total, rate, label);
                        updateProgress(st, ext, pm, done, total, rate, pretty, false);
                    }
                } else if (ln.startsWith("EVENT\tROMFS_READY")) {
                    st.romfsReady = true;
                    st.save(ext);
                    Model m = new Model(ext, getFilesDir());
                    if (m.vmap().isFile() && m.vmapKeys().isFile()) {
                        m.writeVmapSourceUris(st.uris);
                        LauncherActivity.mountVmapIfNeeded(this);
                    } else {
                        LauncherActivity.nativeSetRomfs(new File(ext, "RomFS").getPath());
                    }
                    notifyUi(st, true);
                }
            }
        }
        int rc = (p != null) ? p.waitFor() : LauncherActivity.nativeWaitPid(nativePid);
        activeProc = null;
        activePid = 0;
        try { errT.join(1000); } catch (InterruptedException ignored) { }
        if (rc != 0 && !pauseRequested && !cancelRequested && errBuf.length() > 0) {
            st.error = errBuf.toString().trim();
        }
        return rc;
    }

    private boolean handleStop(ConvertState st, File ext) {
        if (cancelRequested) {
            ConvertState.clear(ext);
            st.status = ConvertState.IDLE;
            notifyUi(st, false);
            return true;
        }
        if (pauseRequested) {
            st.status = ConvertState.PAUSED;
            st.save(ext);
            notifyUi(st, false);
            postFinalNotif(Tr.s("Conversão pausada", "Conversion paused"),
                    String.format(Tr.num(), Tr.s("Pausada em %.1f%%. Toque para retomar de onde parou.", "Paused at %.1f%%. Tap to resume where you left off."), st.overallPm / 10.0));
            return true;
        }
        return false;
    }

    private void updateProgress(ConvertState st, File ext, int stagePm, long done, long total, long rate, String detail, boolean romfsJustReady) {
        st.stagePm = Math.max(0, Math.min(1000, stagePm));
        st.overallPm = ConvertState.computeOverall(st.stage, st.stagePm);
        st.done = done; st.total = total; st.rate = rate;
        st.detail = detail;
        long now = SystemClock.uptimeMillis();
        if (now - lastSaveMs >= 800 || st.stagePm == 1000) {
            st.save(ext);
            lastSaveMs = now;
        }
        if (now - lastNotifMs >= 450 || st.stagePm == 1000) {
            NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
            if (nm != null) nm.notify(NOTIF_ID, buildProgressNotif(st));
            lastNotifMs = now;
        }
        notifyUi(st, romfsJustReady);
    }

    private void notifyUi(ConvertState st, boolean romfsJustReady) {
        ConvertState snap = st.copy();
        sLatest = snap;
        Listener l = sListener;
        if (l != null) l.onConvertUpdate(snap, romfsJustReady);
    }

    private String formatDetail(int stage, long done, long total, long rate, String label) {
        if (stage == 1 && total > 1024 * 1024) {
            String rateStr = rate > 0 ? String.format(Tr.num(), " · %.0f MB/s", rate / 1048576.0) : "";
            if (total >= 1073741824L) {
                return String.format(Tr.num(), "%s · %.1f / %.1f GB%s", label, done / 1073741824.0, total / 1073741824.0, rateStr);
            }
            return String.format(Tr.num(), "%s · %.0f / %.0f MB%s", label, done / 1048576.0, total / 1048576.0, rateStr);
        }
        if (stage == 3 && total > 100 && !label.startsWith("Analisando") && !label.startsWith("Empacotando")) {
            String eta = "";
            if (rate > 5 && total > done) {
                long sec = (total - done) / rate;
                eta = sec >= 60 ? String.format(Tr.num(), " · ~%d min", (sec + 59) / 60) : String.format(Tr.num(), " · ~%ds", sec);
            }
            return String.format(Tr.num(), "%,d / %,d shaders%s", done, total, eta);
        }
        return label;
    }

    private File ensureRuntimeUnpacked(File internal, ConvertState st, File ext) throws IOException {
        File dir = new File(internal, "conv");
        File ver = new File(dir, ".ver");
        if (ver.isFile()) {
            try {
                String got = new String(java.nio.file.Files.readAllBytes(ver.toPath()), StandardCharsets.UTF_8).trim();
                if (RUNTIME_VER.equals(got) && new File(dir, "dotnet/nxconv.dll").isFile() && new File(dir, "py/stdlib.zip").isFile()) {
                    ensureDotnetLibSymlinks(new File(dir, "dotnet"), new File(getApplicationInfo().nativeLibraryDir));
                    return dir;
                }
            } catch (IOException ignored) { }
        }
        updateProgress(st, ext, 0, 0, 1, 0, Tr.s("Preparando ferramentas do conversor...", "Preparing converter tools..."), false);
        dir.mkdirs();
        byte[] buf = new byte[128 * 1024];
        try (InputStream in = getAssets().open("conv/runtime.zip"); ZipInputStream zis = new ZipInputStream(in)) {
            for (ZipEntry e; (e = zis.getNextEntry()) != null;) {
                File out = new File(dir, e.getName());
                if (!out.getCanonicalPath().startsWith(dir.getCanonicalPath())) continue;
                if (e.isDirectory()) { out.mkdirs(); continue; }
                File parent = out.getParentFile(); if (parent != null) parent.mkdirs();
                try (FileOutputStream fos = new FileOutputStream(out)) {
                    for (int n; (n = zis.read(buf)) > 0;) fos.write(buf, 0, n);
                }
            }
        }
        try (FileOutputStream fos = new FileOutputStream(ver)) { fos.write((RUNTIME_VER + "\n").getBytes(StandardCharsets.UTF_8)); }
        ensureDotnetLibSymlinks(new File(dir, "dotnet"), new File(getApplicationInfo().nativeLibraryDir));
        return dir;
    }

    private static void ensureDotnetLibSymlinks(File dotnetDir, File libDir) {
        if (!dotnetDir.isDirectory() || !libDir.isDirectory()) return;
        File[] sos = libDir.listFiles();
        if (sos == null) return;
        for (File so : sos) {
            String name = so.getName();
            if (!name.endsWith(".so")) continue;
            File dst = new File(dotnetDir, name);
            try {
                if (dst.exists() || java.nio.file.Files.isSymbolicLink(dst.toPath())) dst.delete();
                android.system.Os.symlink(so.getPath(), dst.getPath());
            } catch (Exception ignored) { }
        }
    }

    private void ensureDefaultEnv(File ext) {
        File env = new File(ext, "env.txt");
        if (env.isFile() && env.length() > 20) return;
        String base = ext.getPath();
        // the paths of this install's own files, then the profile the port is played with (assets/launcher/env-default.txt, made from env-play.txt by launcher_apk.py)
        String profile = "";
        try (java.io.InputStream in = getAssets().open("launcher/env-default.txt")) {
            java.io.ByteArrayOutputStream o = new java.io.ByteArrayOutputStream(); byte[] b = new byte[4096]; for (int k; (k = in.read(b)) > 0; ) o.write(b, 0, k);
            profile = new String(o.toByteArray(), StandardCharsets.UTF_8);
        } catch (IOException e) { profile = "DM_VK_DRIVER=libvulkan_freedreno.so\nDM_VK_MT_REPLAY=1\nDM_FG=2\n"; }
        String txt =
            "DM_ROMFS=" + base + "/RomFS\n" +
            "DM_AOC_DIR=" + base + "/aoc\n" +
            "DM_VK_SHADERS=" + base + "/shaders.dmsv\n" + profile;
        try (FileOutputStream o = new FileOutputStream(env)) { o.write(txt.getBytes(StandardCharsets.UTF_8)); }
        catch (IOException ignored) { }
    }

    // ---------------- ANDROID NOTIFICATIONS ----------------
    private void ensureChannels() {
        if (Build.VERSION.SDK_INT < 26) return;
        NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (nm == null) return;
        NotificationChannel ch1 = new NotificationChannel(CH_PROGRESS, Tr.s("Progresso da conversão", "Conversion progress"), NotificationManager.IMPORTANCE_LOW);
        ch1.setShowBadge(false);
        nm.createNotificationChannel(ch1);
        NotificationChannel ch2 = new NotificationChannel(CH_DONE, Tr.s("Status da conversão", "Conversion status"), NotificationManager.IMPORTANCE_DEFAULT);
        nm.createNotificationChannel(ch2);
    }

    private PendingIntent openAppIntent() {
        Intent open = new Intent(this, LauncherActivity.class).setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        int fl = PendingIntent.FLAG_UPDATE_CURRENT | (Build.VERSION.SDK_INT >= 23 ? PendingIntent.FLAG_IMMUTABLE : 0);
        return PendingIntent.getActivity(this, 1, open, fl);
    }

    private Notification buildProgressNotif(ConvertState st) {
        Intent pauseI = new Intent(this, ConvertService.class).setAction(ACTION_PAUSE);
        int fl = PendingIntent.FLAG_UPDATE_CURRENT | (Build.VERSION.SDK_INT >= 23 ? PendingIntent.FLAG_IMMUTABLE : 0);
        PendingIntent pausePi = PendingIntent.getService(this, 2, pauseI, fl);
        Notification.Builder b = Build.VERSION.SDK_INT >= 26 ? new Notification.Builder(this, CH_PROGRESS) : new Notification.Builder(this);
        String pct = String.format(Tr.num(), "%.1f%%", st.overallPm / 10.0);
        b.setContentTitle(st.stageTitle() + " (" + pct + ")")
         .setContentText(st.detail)
         .setSmallIcon(android.R.drawable.stat_sys_download)
         .setOngoing(true)
         .setOnlyAlertOnce(true)
         .setProgress(1000, st.overallPm, false)
         .setContentIntent(openAppIntent())
         .addAction(new Notification.Action.Builder(null, Tr.s("Pausar", "Pause"), pausePi).build());
        if (Build.VERSION.SDK_INT >= 31) b.setForegroundServiceBehavior(Notification.FOREGROUND_SERVICE_IMMEDIATE);
        return b.build();
    }

    private void postFinalNotif(String title, String body) {
        NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (nm == null) return;
        Notification.Builder b = Build.VERSION.SDK_INT >= 26 ? new Notification.Builder(this, CH_DONE) : new Notification.Builder(this);
        b.setContentTitle(title)
         .setContentText(body)
         .setSmallIcon(android.R.drawable.stat_sys_download_done)
         .setAutoCancel(true)
         .setContentIntent(openAppIntent());
        nm.notify(NOTIF_DONE_ID, b.build());
    }

    private static void deleteTree(File f) {
        if (f == null || !f.exists()) return;
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) for (File k : kids) deleteTree(k);
        }
        f.delete();
    }

    private static int parseInt(String s, int def) { try { return Integer.parseInt(s.trim()); } catch (Exception e) { return def; } }
    private static long parseLong(String s, long def) { try { return Long.parseLong(s.trim()); } catch (Exception e) { return def; } }
}
