package org.nx2a.rise;

import android.app.Dialog;
import android.app.NativeActivity;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.drawable.ColorDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;
import android.util.Log;
import android.view.KeyEvent;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.FrameLayout;
import java.util.ArrayList;
import java.util.List;

/** The app's entry: the game's NativeActivity (libdmhost.so, front_android.cumul.c) with the launcher in a window of its own on top. The game waits
 *  (nativeDefer) until the player taps; then the launcher goes to black, the host starts behind it on the same surface, and once the game has shown a few
 *  frames the launcher's window goes away: no second activity, no visible switch, the system bars hidden throughout. */
public final class LauncherActivity extends NativeActivity {
    static { System.loadLibrary("dmhost"); }
    static native void nativeDefer();
    static native int nativeSaveImport(String name);
    static native int nativeStart();
    static native long nativePresents();
    static native void nativeVolume(int pct);
    static native byte[] nativePakFile(String path);
    static native int nativeClearCloexec(int fd);
    static native int[] nativeSpawnWithFds(String[] argv, String[] envp, int[] keepFds);
    static native int nativeWaitPid(int pid);
    static native void nativeSetRomfs(String path);
    static native int nativeVmapLoad(String vmapPath, String keysPath, int[] fds);
    static native long nativeVmapTotalBytes();
    static native void nativeHudEnable(boolean on);
    static native void nativeTouch(long buttons, int lx, int ly, int rx, int ry);
    static native void nativeTouchScreen(int[] ids, float[] xs, float[] ys, int count);
    static native void nativeSetMenuOpen(boolean open);
    static native int nativeConsumeMenuToggle();
    static native int nativeConsumeMenuKeys();
    static native void nativeGetLiveSettings(int[] out16);
    static native void nativeApplySetting(int key, int val);
    static native void nativeHudState(int[] out8);
    static native int nativeConsumeEditReq();

    private static volatile LauncherActivity sInstance;

    /** Called from front_android.cumul.c's input thread (<1 ms wakeup on Android Back or controller keys in menu). */
    static void onNativeSignal() {
        LauncherActivity a = sInstance;
        if (a != null) a.ui.post(a::pollNativeSignals);
    }

    /** Mount direct XCI/NSP vmap in C if extracted disk RomFS is absent and romfs.vmap exists.
     *  C duplicates all source fds via dup(), so Java closes all ParcelFileDescriptors immediately in finally. */
    static boolean mountVmapIfNeeded(Context ctx) {
        Model m = new Model(ctx.getExternalFilesDir(null), ctx.getFilesDir());
        if (m.hasDiskRomfs()) return true;
        if (!m.hasVmap()) return false;
        List<String> uris = m.readVmapSourceUris();
        if (uris.isEmpty()) return false;
        List<ParcelFileDescriptor> pfds = new ArrayList<>();
        try {
            int[] fds = new int[uris.size()];
            for (int i = 0; i < uris.size(); i++) {
                ParcelFileDescriptor pfd = ctx.getContentResolver().openFileDescriptor(Uri.parse(uris.get(i)), "r");
                if (pfd == null) { Log.w(GameAssets.TAG, "vmap source unavailable: " + uris.get(i)); return false; }
                pfds.add(pfd);
                fds[i] = pfd.getFd();
            }
            int rc = nativeVmapLoad(m.vmap().getPath(), m.vmapKeys().getPath(), fds);
            if (rc != 0) Log.w(GameAssets.TAG, "nativeVmapLoad failed: " + rc);
            return rc == 0;
        } catch (Exception e) {
            Log.w(GameAssets.TAG, "mountVmapIfNeeded failed", e);
            return false;
        } finally {
            for (ParcelFileDescriptor p : pfds) { try { p.close(); } catch (Exception ignored) { } }
        }
    }

    static final int PICK_KEYS = 1, PICK_GAME = 2, PICK_DRIVER = 3, REQ_NOTIF = 4, PICK_SAVE = 5;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private Dialog dialog; private LauncherView view;
    private boolean entering;
    private Dialog hudDialog; private FrameLayout hudRoot;
    private TouchOverlay touchOverlay; private FpsHud fpsHud; private InGameMenuView inGameMenu;
    private final int[] hudState = new int[8];
    private boolean hudAttached, hudPolling, hudTouchable = true;
    private boolean lastTextOpen, lastPadsInUse, lastShowFps, lastShowOverlay = true;
    private final Runnable hudTick = new Runnable() {
        @Override public void run() {
            if (!hudPolling || !hudAttached) return;
            syncGameHud();
            ui.postDelayed(this, 200);
        }
    };

    @Override protected void onCreate(Bundle state) {
        sInstance = this;
        boolean alreadyRunning = nativePresents() > 0;
        if (!alreadyRunning) nativeDefer();
        super.onCreate(state);
        immersive(getWindow());
        if (alreadyRunning) { entering = true; attachGameHud(); return; }   // Activity recreated while game is running: keep the game on screen without re-showing the launcher
        mountVmapIfNeeded(this);
        view = new LauncherView(this);
        dialog = new Dialog(this, android.R.style.Theme_Black_NoTitleBar_Fullscreen) {
            @Override public void onBackPressed() { view.back(); }
            @Override public boolean dispatchKeyEvent(KeyEvent e) { return view.key(e) || super.dispatchKeyEvent(e); }
            @Override public void onWindowFocusChanged(boolean f) { if (f) immersive(getWindow()); }
        };
        dialog.setCancelable(false);
        dialog.setContentView(view);
        Window w = dialog.getWindow();
        w.setBackgroundDrawable(new ColorDrawable(Color.BLACK));
        w.setLayout(WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.MATCH_PARENT);
        w.setWindowAnimations(0);
        w.addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN | WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS);
        w.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
        immersive(w);
        dialog.show();
        immersive(w);
        syncConversionOnOpen();
    }

    @SuppressWarnings("deprecation")
    @Override public void onBackPressed() {
        if (entering && dialog == null) {
            if (hudAttached) handleBackFromGame();
            return;
        }
        super.onBackPressed();
    }

    private void syncConversionOnOpen() {
        ConvertService.setListener((st, romfsJustReady) -> ui.post(() -> {
            if (view != null) view.onConvertUpdate(st, romfsJustReady);
        }));
        if (ConvertService.isRunning() && ConvertService.latest() != null) {
            view.onConvertUpdate(ConvertService.latest(), false);
            return;
        }
        ConvertState saved = ConvertState.load(getExternalFilesDir(null));
        if (ConvertState.RUNNING.equals(saved.status)) {
            view.onConvertUpdate(saved, false);
            requestNotifPermission();
            ConvertService.resume(this);
        } else if (ConvertState.PAUSED.equals(saved.status) || ConvertState.ERROR.equals(saved.status)) {
            view.onConvertUpdate(saved, false);
        } else if (ConvertState.DONE.equals(saved.status)) {
            ConvertState.clear(getExternalFilesDir(null));
        }
    }

    void requestNotifPermission() {
        if (Build.VERSION.SDK_INT >= 33) {
            if (checkSelfPermission("android.permission.POST_NOTIFICATIONS") != android.content.pm.PackageManager.PERMISSION_GRANTED) {
                try { requestPermissions(new String[]{"android.permission.POST_NOTIFICATIONS"}, REQ_NOTIF); } catch (RuntimeException ignored) { }
            }
        }
    }

    /** No status bar, navigation bar or gesture handle; an edge swipe shows them for a moment (Android lets no app block it: see the study) */
    @SuppressWarnings("deprecation")
    static void immersive(Window w) {
        if (w == null) return;
        WindowManager.LayoutParams lp = w.getAttributes();
        lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS; w.setAttributes(lp);
        if (Build.VERSION.SDK_INT >= 30) {
            w.setDecorFitsSystemWindows(false);
            WindowInsetsController c = w.getInsetsController();
            if (c != null) { c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE); c.hide(WindowInsets.Type.systemBars()); }
        } else {
            w.getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        }
    }
    @Override public void onWindowFocusChanged(boolean f) { super.onWindowFocusChanged(f); if (f) immersive(getWindow()); }

    /** The player tapped: the launcher has faded to black (LauncherView), the game starts behind it */
    void enter() {
        if (entering) return; entering = true;
        if (view != null && !view.prefs.hasDiskRomfs() && view.prefs.hasVmap() && nativeVmapTotalBytes() == 0) {
            if (!mountVmapIfNeeded(this)) {
                entering = false;
                view.enterVmapMissing();
                return;
            }
        }
        int r = nativeStart();
        Log.i(GameAssets.TAG, "enter: nativeStart " + r);
        if (r < 0) { entering = false; view.enterFailed(); return; }
        if (view.prefs.pin()) try { startLockTask(); } catch (RuntimeException e) { Log.w(GameAssets.TAG, "screen pinning refused", e); }
        final long since = SystemClock.uptimeMillis();
        ui.post(new Runnable() { public void run() {
            // the game's first frames are its own black: a few presented and the window under the launcher is the game's; 20 s at most
            if (nativePresents() >= 8 || SystemClock.uptimeMillis() - since > 20000) lift(); else ui.postDelayed(this, 50);
        } });
    }
    private void lift() {
        if (dialog == null) return;
        view.stop();
        dialog.dismiss(); dialog = null;
        immersive(getWindow());
        attachGameHud();
        Log.i(GameAssets.TAG, "the launcher's window is gone: the game has the screen");
    }

    private void attachGameHud() {
        if (hudAttached) return;
        hudAttached = true;
        nativeHudEnable(true);
        nativeHudState(hudState);
        if (hudState[6] == 0) { hudAttached = false; return; }   // DM_JAVA_HUD=0: keep legacy Vulkan overlay with zero extra window

        hudRoot = new FrameLayout(this);
        hudRoot.setFitsSystemWindows(false);

        touchOverlay = new TouchOverlay(this);
        Model m = new Model(getExternalFilesDir(null), getFilesDir());
        touchOverlay.setRumbleEnabled(m.rumble());
        touchOverlay.setOpacitySync(pct -> nativeApplySetting(InGameMenuView.KEY_OPACITY, pct));

        fpsHud = new FpsHud(this);
        fpsHud.setVisibility(m.fps() ? View.VISIBLE : View.GONE);

        inGameMenu = new InGameMenuView(this, new InGameMenuView.Host() {
            @Override public void onMenuClosed() {
                nativeSetMenuOpen(false);
                syncHudLayers();
            }
            @Override public void onRequestEditLayout() {
                nativeSetMenuOpen(false);
                if (touchOverlay != null) {
                    touchOverlay.setVisibility(View.VISIBLE);
                    touchOverlay.enterLiveEdit(() -> syncHudLayers());
                }
                syncHudLayers();
            }
            @Override public void onSettingsChanged() {
                int[] live = new int[16];
                nativeGetLiveSettings(live);
                lastShowFps = live[4] != 0;
                lastShowOverlay = live[5] != 0;
                if (touchOverlay != null) {
                    touchOverlay.setRumbleEnabled(live[6] != 0);
                    touchOverlay.reloadConfig();
                }
                syncHudLayers();
            }
            @Override public void onExitGame() {
                exitGame();
            }
        });

        hudRoot.addView(touchOverlay, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        hudRoot.addView(fpsHud, fpsHud.createLayoutParams());
        hudRoot.addView(inGameMenu, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));

        // Separate non-focusable sub-window above NativeActivity's taken Vulkan surface:
        // draws TouchOverlay, FpsHud and InGameMenuView reliably over Vulkan without ever stealing focus (zero OutOfFocus).
        hudDialog = new Dialog(this, android.R.style.Theme_Translucent_NoTitleBar_Fullscreen);
        hudDialog.setCancelable(false);
        hudDialog.setContentView(hudRoot);
        Window w = hudDialog.getWindow();
        if (w != null) {
            w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            w.setLayout(WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.MATCH_PARENT);
            w.setWindowAnimations(0);
            w.addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                    | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                    | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS
                    | WindowManager.LayoutParams.FLAG_FULLSCREEN);
            w.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
            immersive(w);
        }
        hudDialog.show();
        if (w != null) immersive(w);
        hudTouchable = true;
        hudRoot.requestApplyInsets();
        syncGameHud();
        startHudPoll();
    }

    private void exitGame() {
        nativeSetMenuOpen(false);
        detachGameHud();
        finish();
        System.exit(0);
    }

    private void setHudWindowTouchable(boolean touchable) {
        if (hudTouchable == touchable || hudDialog == null) return;
        hudTouchable = touchable;
        Window w = hudDialog.getWindow();
        if (w == null) return;
        if (touchable) w.clearFlags(WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE);
        else w.addFlags(WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE);
    }

    private void detachGameHud() {
        stopHudPoll();
        nativeSetMenuOpen(false);
        if (touchOverlay != null) touchOverlay.clear();
        if (hudDialog != null) { try { hudDialog.dismiss(); } catch (RuntimeException ignored) { } hudDialog = null; }
        hudRoot = null; touchOverlay = null; fpsHud = null; inGameMenu = null; hudAttached = false;
    }

    private void startHudPoll() {
        if (!hudAttached || hudPolling) return;
        hudPolling = true;
        ui.removeCallbacks(hudTick);
        ui.post(hudTick);
    }

    private void stopHudPoll() {
        hudPolling = false;
        ui.removeCallbacks(hudTick);
    }

    private void pollNativeSignals() {
        if (!hudAttached) return;
        int toggles = nativeConsumeMenuToggle();
        if ((toggles & 1) != 0) handleBackFromGame();
        int keys = nativeConsumeMenuKeys();
        if (keys != 0 && inGameMenu != null && inGameMenu.isOpen()) inGameMenu.onPadKeys(keys);
    }

    private void handleBackFromGame() {
        if (!hudAttached || lastTextOpen) return;
        if (touchOverlay != null && touchOverlay.isEditing()) {
            touchOverlay.cancelLiveEdit();
            syncHudLayers();
            return;
        }
        if (inGameMenu != null && inGameMenu.isOpen()) {
            inGameMenu.handleBack();
            return;
        }
        if (inGameMenu != null) {
            if (touchOverlay != null) touchOverlay.clear();
            nativeSetMenuOpen(true);
            inGameMenu.openMenu();
            syncHudLayers();
        }
    }

    private void syncHudLayers() {
        if (!hudAttached) return;
        boolean menuOpen = inGameMenu != null && inGameMenu.isOpen();
        boolean editing = touchOverlay != null && touchOverlay.isEditing();

        if (lastTextOpen) {
            if (menuOpen) inGameMenu.closeMenu();
            if (editing) touchOverlay.cancelLiveEdit();
            menuOpen = false;
            editing = false;
        }

        if (fpsHud != null) {
            int wantFps = (lastShowFps && !lastTextOpen && !menuOpen && !editing) ? View.VISIBLE : View.GONE;
            if (fpsHud.getVisibility() != wantFps) fpsHud.setVisibility(wantFps);
        }

        boolean touchVisible = !lastTextOpen && !menuOpen && (editing || (!lastPadsInUse && lastShowOverlay));
        if (touchOverlay != null) {
            int vis = touchVisible ? View.VISIBLE : View.GONE;
            if (touchOverlay.getVisibility() != vis) {
                if (!touchVisible) touchOverlay.clear();
                touchOverlay.setVisibility(vis);
            }
        }

        // HUD Dialog must be touchable whenever our menu, live layout editor, or on-screen controls are active,
        // and completely pass-through (FLAG_NOT_TOUCHABLE) when hidden or when native swkbd is open.
        setHudWindowTouchable(!lastTextOpen && (menuOpen || editing || touchVisible));
    }

    private void syncGameHud() {
        if (!hudAttached) return;
        pollNativeSignals();
        nativeHudState(hudState);
        int fps10 = hudState[0];
        boolean textOpen = hudState[2] != 0;
        boolean padsInUse = hudState[3] != 0;
        boolean showFps = hudState[4] != 0;
        boolean showOverlay = hudState[5] != 0;
        boolean javaHudActive = hudState[6] != 0;

        if (!javaHudActive) {
            detachGameHud();
            return;
        }

        lastTextOpen = textOpen;
        lastPadsInUse = padsInUse;
        lastShowFps = showFps;
        lastShowOverlay = showOverlay;

        if (fpsHud != null) fpsHud.setFps10(fps10);
        if (inGameMenu != null) inGameMenu.setLiveFps10(fps10);

        if (nativeConsumeEditReq() != 0 && touchOverlay != null) {
            touchOverlay.setVisibility(View.VISIBLE);
            touchOverlay.enterLiveEdit(() -> syncHudLayers());
        }

        syncHudLayers();
    }

    /** Sistema → Licenças de terceiros: assets/launcher/LICENSES.txt (launcher/make_licenses.py) in a plain scrolling text, closed by Back or a tap outside */
    void showLicenses() {
        String text;
        try (java.io.InputStream in = getAssets().open("launcher/LICENSES.txt")) {   // (InputStream.readAllBytes is API 33; the app runs from 29)
            java.io.ByteArrayOutputStream o = new java.io.ByteArrayOutputStream(); byte[] b = new byte[16384]; for (int k; (k = in.read(b)) > 0; ) o.write(b, 0, k);
            text = new String(o.toByteArray(), java.nio.charset.StandardCharsets.UTF_8); }
        catch (java.io.IOException e) { view.toast(Tr.s("Licenças não encontradas", "Licenses not found")); return; }
        android.widget.TextView tv = new android.widget.TextView(this);
        tv.setText(text); tv.setTextColor(0xFFE8E0CC); tv.setTextSize(android.util.TypedValue.COMPLEX_UNIT_SP, 11); tv.setTypeface(android.graphics.Typeface.MONOSPACE);
        int pad = (int) (16 * getResources().getDisplayMetrics().density); tv.setPadding(pad, pad, pad, pad); tv.setTextIsSelectable(false);
        android.widget.ScrollView sv = new android.widget.ScrollView(this); sv.addView(tv); sv.setBackgroundColor(0xF0101010);
        Dialog d = new Dialog(this, android.R.style.Theme_Black_NoTitleBar_Fullscreen);
        d.setContentView(sv); d.setCanceledOnTouchOutside(true);
        Window dw = d.getWindow(); if (dw != null) immersive(dw);
        d.show();
    }

    void pick(int what) {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*");
        i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        if (what == PICK_GAME) i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        try { startActivityForResult(i, what); } catch (RuntimeException e) { view.toast(Tr.s("Não há seletor de arquivos neste aparelho", "This device has no file picker")); }
    }
    @Override protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (res != RESULT_OK || data == null || view == null) return;
        if (req == PICK_KEYS && data.getData() != null) view.keysPicked(data.getData());
        if (req == PICK_DRIVER && data.getData() != null) view.driverPicked(data.getData());
        if (req == PICK_SAVE && data.getData() != null) view.savePicked(data.getData());
        if (req == PICK_GAME) {
            java.util.ArrayList<Uri> u = new java.util.ArrayList<>();
            if (data.getClipData() != null) for (int k = 0; k < data.getClipData().getItemCount(); k++) u.add(data.getClipData().getItemAt(k).getUri());
            else if (data.getData() != null) u.add(data.getData());
            for (Uri uri : u) {
                try { getContentResolver().takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION); }
                catch (SecurityException ignored) { }
            }
            view.gamePicked(u);
        }
    }
    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        immersive(getWindow());
        if (dialog != null) immersive(dialog.getWindow());
        if (view != null && ConvertService.isRunning() && ConvertService.latest() != null) view.onConvertUpdate(ConvertService.latest(), false);
    }
    @Override protected void onResume() {
        super.onResume();
        immersive(getWindow());
        if (view != null && dialog != null) {
            view.resume();
            if (ConvertService.isRunning() && ConvertService.latest() != null) view.onConvertUpdate(ConvertService.latest(), false);
        }
        if (dialog != null) immersive(dialog.getWindow());
        if (hudDialog != null) immersive(hudDialog.getWindow());
        if (hudAttached) startHudPoll();
    }
    @Override protected void onPause() {
        if (view != null && dialog != null) view.pause();
        stopHudPoll();
        if (touchOverlay != null) touchOverlay.clear();
        super.onPause();
    }
    @Override protected void onDestroy() {
        if (sInstance == this) sInstance = null;
        detachGameHud();
        ConvertService.setListener(null);
        if (dialog != null) { if (view != null) view.stop(); dialog.dismiss(); dialog = null; }
        super.onDestroy();
    }
}
