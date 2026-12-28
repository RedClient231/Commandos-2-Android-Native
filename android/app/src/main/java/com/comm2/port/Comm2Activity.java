package com.comm2.port;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import org.libsdl.app.SDLActivity;

public class Comm2Activity extends SDLActivity {
    private static native void nativeSetGameDir(String path);
    private static native void nativeSetAssetsReady(boolean ready);
    private static native void nativeSetKey(int vk, int scancode, boolean down);
    private static native void nativeSetRmbMode(boolean enabled);
    private static native void nativeSetPanMode(boolean enabled);
    private static native void nativeSetDisplayAspect(int mode);
    private static native void nativeClickAt(int button, int gx, int gy);
    private static native void nativeExecCheat(int cmd);
    private static native int  nativeGetCheatState();

    // Cheat command IDs matching src/gfx/ddraw_gles3.cpp
    private static final int CHEAT_CMD_GONZO      = 1;
    private static final int CHEAT_CMD_GOD        = 2;
    private static final int CHEAT_CMD_INVISIBLE  = 3;
    private static final int CHEAT_CMD_TELEPORT   = 4;
    private static final int CHEAT_CMD_FPS        = 5;
    private static final int CHEAT_CMD_WIN        = 6;
    private static final int CHEAT_CMD_AREA_PREV  = 7;
    private static final int CHEAT_CMD_AREA_NEXT  = 8;
    private static final int CHEAT_CMD_ALL_OFF    = 9;

    // Cheat state bitmask matching src/gfx/ddraw_gles3.cpp
    private static final int CHEAT_BIT_IN_MISSION = 0x01;
    private static final int CHEAT_BIT_GONZO      = 0x02;
    private static final int CHEAT_BIT_GOD        = 0x04;
    private static final int CHEAT_BIT_INVISIBLE  = 0x08;
    private static final int CHEAT_BIT_FPS        = 0x10;
    private static final int CHEAT_BIT_TELEPORT   = 0x20;

    private static final String PREFS_NAME = "comm2_prefs";
    private static final String KEY_DISPLAY_ASPECT = "display_aspect";
    private static final String[] ASPECT_LABELS = new String[] { "4:3", "16:9", "FULL" };
    private static final int[] ASPECT_COLORS = new int[] {
        Color.argb(150, 50, 75, 85),
        Color.argb(170, 55, 85, 145),
        Color.argb(185, 32, 130, 82)
    };

    private TacticalOverlayView mOverlay;
    private boolean mTacticalVisible = false;
    private boolean mRmbMode = false;
    private boolean mPanMode = false;
    private int mDisplayAspect = 0; // 0=4:3, 1=16:9, 2=FULL

    // Official Cheats Overlay state
    private boolean mCheatMenuVisible = false;
    private boolean mWinConfirmArmed = false;
    private int mLastCheatMask = -1;
    private View mCheatPanel;
    private TextView mCheatPillBtn;
    private TextView mRmbBtn;
    private TextView mPanBtn;
    private TextView mTeleportBanner;
    private TextView mCheatStatusTag;
    private TextView mBadgeGonzo;
    private TextView mBadgeGod;
    private TextView mBadgeInvis;
    private TextView mBadgeTp;
    private TextView mBadgeFps;
    private TextView mBtnAreaPrev;
    private TextView mBtnAreaNext;
    private TextView mBtnWinMission;

    private final Handler mUiHandler = new Handler(Looper.getMainLooper());
    private final Runnable mResetWinConfirm = () -> {
        mWinConfirmArmed = false;
        refreshCheatUi(true);
    };
    private final Runnable mCheatPollTask = new Runnable() {
        @Override
        public void run() {
            refreshCheatUi(false);
            mUiHandler.postDelayed(this, 300);
        }
    };

    private View mExtractOverlay;
    private ProgressBar mExtractBar;
    private TextView mExtractStatus;
    private volatile boolean mExtracting = false;

    @Override
    protected String[] getLibraries() {
        return new String[] { "SDL2", "main" };
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 28) {
            WindowManager.LayoutParams lp = getWindow().getAttributes();
            lp.layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(lp);
        }
        hideSystemUi();

        File ext = getExternalFilesDir(null);
        if (ext != null) {
            ext.mkdirs();
            try { nativeSetGameDir(ext.getAbsolutePath()); } catch (Throwable ignored) {}
        }

        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        mDisplayAspect = Math.max(0, Math.min(2, prefs.getInt(KEY_DISPLAY_ASPECT, 0)));
        if (getIntent() != null && getIntent().hasExtra("aspect")) {
            mDisplayAspect = Math.max(0, Math.min(2, getIntent().getIntExtra("aspect", mDisplayAspect)));
        }
        try { nativeSetDisplayAspect(mDisplayAspect); } catch (Throwable ignored) {}

        mTacticalVisible = getIntent() != null && getIntent().getBooleanExtra("tactical", false);
        attachTacticalOverlay();
        checkAndExtractBundledAssets(ext);
    }

    private static final class AssetEntry {
        final String relPath;
        final long size;
        AssetEntry(String relPath, long size) {
            this.relPath = relPath;
            this.size = size;
        }
    }

    private void showExtractOverlay(long totalBytes) {
        if (!(mLayout instanceof ViewGroup)) return;
        FrameLayout bg = new FrameLayout(this);
        bg.setBackgroundColor(Color.argb(245, 10, 14, 11));
        bg.setClickable(true);

        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setGravity(Gravity.CENTER_HORIZONTAL);
        box.setPadding(dp(24), dp(20), dp(24), dp(20));
        box.setBackground(makeRoundedBg(
            Color.argb(240, 18, 25, 20), Color.argb(220, 102, 158, 104), 10, 1));

        TextView title = new TextView(this);
        title.setText("COMMANDOS 2: MEN OF COURAGE");
        title.setTextColor(Color.rgb(238, 208, 118));
        title.setTextSize(15.0f);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setGravity(Gravity.CENTER);
        box.addView(title);

        TextView sub = new TextView(this);
        sub.setText("First-time setup — extracting bundled game files...");
        sub.setTextColor(Color.rgb(190, 208, 192));
        sub.setTextSize(11.5f);
        sub.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams subLp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        subLp.setMargins(0, dp(6), 0, dp(14));
        box.addView(sub, subLp);

        mExtractBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        mExtractBar.setIndeterminate(false);
        mExtractBar.setMax(1000);
        mExtractBar.setProgress(0);
        LinearLayout.LayoutParams barLp = new LinearLayout.LayoutParams(dp(320), dp(14));
        barLp.setMargins(0, 0, 0, dp(10));
        box.addView(mExtractBar, barLp);

        mExtractStatus = new TextView(this);
        mExtractStatus.setText(String.format(Locale.US, "0%%  (0.0 / %.0f MB)", totalBytes / (1024.0 * 1024.0)));
        mExtractStatus.setTextColor(Color.rgb(225, 236, 225));
        mExtractStatus.setTextSize(11.0f);
        mExtractStatus.setGravity(Gravity.CENTER);
        box.addView(mExtractStatus);

        FrameLayout.LayoutParams boxLp = new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        boxLp.gravity = Gravity.CENTER;
        bg.addView(box, boxLp);

        mExtractOverlay = bg;
        mLayout.addView(bg, new ViewGroup.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    private void checkAndExtractBundledAssets(final File destRoot) {
        if (destRoot == null) {
            try { nativeSetAssetsReady(true); } catch (Throwable ignored) {}
            return;
        }
        List<AssetEntry> manifest = new ArrayList<>();
        try (InputStream is = getAssets().open("comm2/manifest.txt");
             BufferedReader br = new BufferedReader(new InputStreamReader(is, StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                line = line.trim();
                if (line.isEmpty()) continue;
                int sep = line.lastIndexOf('|');
                if (sep <= 0) continue;
                String rel = line.substring(0, sep);
                long sz = Long.parseLong(line.substring(sep + 1));
                manifest.add(new AssetEntry(rel, sz));
            }
        } catch (Throwable notBundled) {
            // Light (~14 MB) APK without bundled game data: launch immediately!
            try { nativeSetAssetsReady(true); } catch (Throwable ignored) {}
            return;
        }

        final List<AssetEntry> pending = new ArrayList<>();
        long totalNeeded = 0;
        for (AssetEntry e : manifest) {
            File outFile = new File(destRoot, e.relPath);
            boolean isUserSave = e.relPath.toUpperCase(Locale.ROOT).startsWith("OUTPUT/");
            if (isUserSave) {
                if (!outFile.exists()) {
                    pending.add(e);
                    totalNeeded += e.size;
                }
            } else {
                if (!outFile.exists() || outFile.length() != e.size) {
                    pending.add(e);
                    totalNeeded += e.size;
                }
            }
        }

        if (pending.isEmpty()) {
            Log.i("COMM2", "All " + manifest.size() + " bundled game files already extracted and verified.");
            try { nativeSetAssetsReady(true); } catch (Throwable ignored) {}
            return;
        }

        final long totalBytes = Math.max(1L, totalNeeded);
        Log.i("COMM2", "Extracting " + pending.size() + " bundled game files (" +
                (totalBytes / (1024 * 1024)) + " MB) to " + destRoot.getAbsolutePath());
        mExtracting = true;
        showExtractOverlay(totalBytes);

        Thread worker = new Thread(() -> {
            long t0 = System.currentTimeMillis();
            long doneBytes = 0;
            long lastUiUpdate = 0;
            byte[] buf = new byte[256 * 1024];
            ZipFile apkZip = null;
            try {
                try {
                    apkZip = new ZipFile(getApplicationInfo().sourceDir);
                } catch (Throwable ignored) {
                    apkZip = null;
                }

                for (AssetEntry e : pending) {
                    File dst = new File(destRoot, e.relPath);
                    File parent = dst.getParentFile();
                    if (parent != null && !parent.exists()) parent.mkdirs();
                    File tmp = new File(dst.getAbsolutePath() + ".part");
                    if (tmp.exists()) tmp.delete();

                    InputStream rawIn = null;
                    if (apkZip != null) {
                        ZipEntry ze = apkZip.getEntry("assets/comm2/" + e.relPath);
                        if (ze != null) rawIn = apkZip.getInputStream(ze);
                    }
                    if (rawIn == null) {
                        rawIn = getAssets().open("comm2/" + e.relPath);
                    }

                    final String curName = dst.getName();
                    try (InputStream in = new BufferedInputStream(rawIn, buf.length);
                         BufferedOutputStream out = new BufferedOutputStream(new FileOutputStream(tmp), buf.length)) {
                        int n;
                        while ((n = in.read(buf)) > 0) {
                            out.write(buf, 0, n);
                            doneBytes += n;
                            long now = System.currentTimeMillis();
                            if (now - lastUiUpdate >= 100) {
                                lastUiUpdate = now;
                                final long snap = doneBytes;
                                final int permille = (int) Math.min(1000L, (snap * 1000L) / totalBytes);
                                mUiHandler.post(() -> {
                                    if (mExtractBar != null) mExtractBar.setProgress(permille);
                                    if (mExtractStatus != null) {
                                        mExtractStatus.setText(String.format(Locale.US,
                                            "%d%%  (%.0f / %.0f MB)  ·  %s",
                                            permille / 10,
                                            snap / (1024.0 * 1024.0),
                                            totalBytes / (1024.0 * 1024.0),
                                            curName));
                                    }
                                });
                            }
                        }
                    }

                    if (dst.exists()) dst.delete();
                    if (!tmp.renameTo(dst)) {
                        throw new RuntimeException("Failed to finalize " + dst.getAbsolutePath());
                    }
                }

                long elapsed = Math.max(1L, System.currentTimeMillis() - t0);
                Log.i("COMM2", String.format(Locale.US,
                    "Bundled asset extraction complete: %.1f MB in %.1fs (%.1f MB/s)",
                    doneBytes / (1024.0 * 1024.0), elapsed / 1000.0,
                    (doneBytes / (1024.0 * 1024.0)) / (elapsed / 1000.0)));

                mExtracting = false;
                mUiHandler.post(() -> {
                    if (mExtractOverlay != null && mLayout instanceof ViewGroup) {
                        ((ViewGroup) mLayout).removeView(mExtractOverlay);
                        mExtractOverlay = null;
                    }
                    try { nativeSetAssetsReady(true); } catch (Throwable ignored) {}
                });
            } catch (final Throwable err) {
                Log.e("COMM2", "Bundled asset extraction failed", err);
                mExtracting = false;
                mUiHandler.post(() -> {
                    if (mExtractStatus != null) {
                        mExtractStatus.setTextColor(Color.rgb(255, 130, 120));
                        mExtractStatus.setText("Extraction failed (need ~2.1 GB free): " + err.getMessage());
                    }
                });
            } finally {
                if (apkZip != null) {
                    try { apkZip.close(); } catch (Throwable ignored) {}
                }
            }
        }, "Comm2AssetExtractor");
        worker.setDaemon(true);
        worker.start();
    }

    @Override
    protected void onResume() {
        super.onResume();
        mUiHandler.removeCallbacks(mCheatPollTask);
        mUiHandler.postDelayed(mCheatPollTask, 250);
    }

    @Override
    protected void onPause() {
        mUiHandler.removeCallbacks(mCheatPollTask);
        mUiHandler.removeCallbacks(mResetWinConfirm);
        super.onPause();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemUi();
    }

    private void hideSystemUi() {
        View decor = getWindow().getDecorView();
        decor.setSystemUiVisibility(
            View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
            | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
            | View.SYSTEM_UI_FLAG_FULLSCREEN);
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    private GradientDrawable makeRoundedBg(int fillColor, int strokeColor, int radiusDp, int strokeDp) {
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(fillColor);
        gd.setCornerRadius(dp(radiusDp));
        if (strokeDp > 0) {
            gd.setStroke(Math.max(1, dp(strokeDp)), strokeColor);
        }
        return gd;
    }

    private TextView makePill(String label, int bgColor) {
        TextView tv = new TextView(this);
        tv.setText(label);
        tv.setTextColor(Color.WHITE);
        tv.setTextSize(10.5f);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setGravity(Gravity.CENTER);
        tv.setPadding(16, 6, 16, 6);
        tv.setBackground(makeRoundedBg(bgColor, Color.argb(120, 210, 225, 215), 5, 1));
        return tv;
    }

    private TextView makeBadgeButton(String text, int bgColor, int strokeColor) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextColor(Color.WHITE);
        tv.setTextSize(10.0f);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setGravity(Gravity.CENTER);
        tv.setPadding(dp(9), dp(4), dp(9), dp(4));
        tv.setMinWidth(dp(56));
        tv.setBackground(makeRoundedBg(bgColor, strokeColor, 5, 1));
        return tv;
    }

    private LinearLayout makeCheatRow(String title, String subtitle, View rightControl) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(8), dp(4), dp(8), dp(4));
        row.setBackground(makeRoundedBg(Color.argb(125, 28, 38, 30), Color.argb(75, 120, 155, 120), 6, 1));

        LinearLayout left = new LinearLayout(this);
        left.setOrientation(LinearLayout.VERTICAL);

        TextView t = new TextView(this);
        t.setText(title);
        t.setTextColor(Color.rgb(238, 244, 236));
        t.setTextSize(11.0f);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        left.addView(t);

        TextView s = new TextView(this);
        s.setText(subtitle);
        s.setTextColor(Color.rgb(162, 182, 164));
        s.setTextSize(9.0f);
        left.addView(s);

        LinearLayout.LayoutParams leftLp = new LinearLayout.LayoutParams(
            0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
        leftLp.setMargins(0, 0, dp(8), 0);
        row.addView(left, leftLp);

        row.addView(rightControl);
        return row;
    }

    private View buildCheatPanel() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(10), dp(8), dp(10), dp(8));
        card.setBackground(makeRoundedBg(
            Color.argb(232, 14, 20, 16),
            Color.argb(220, 96, 152, 98),
            10, 1));
        card.setClickable(true); // Consume taps on the card so they don't pass through to the map

        // Header row: title + live state tag + close button
        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);
        header.setPadding(dp(2), 0, 0, dp(6));

        TextView title = new TextView(this);
        title.setText("OFFICIAL CHEATS");
        title.setTextColor(Color.rgb(236, 206, 112));
        title.setTextSize(12.0f);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        header.addView(title, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f));

        mCheatStatusTag = new TextView(this);
        mCheatStatusTag.setText("MENU");
        mCheatStatusTag.setTextColor(Color.rgb(195, 210, 195));
        mCheatStatusTag.setTextSize(9.0f);
        mCheatStatusTag.setTypeface(Typeface.DEFAULT_BOLD);
        mCheatStatusTag.setPadding(dp(6), dp(2), dp(6), dp(2));
        mCheatStatusTag.setBackground(makeRoundedBg(Color.argb(170, 52, 62, 56), 0, 4, 0));
        LinearLayout.LayoutParams tagLp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tagLp.setMargins(0, 0, dp(6), 0);
        header.addView(mCheatStatusTag, tagLp);

        TextView closeX = makeBadgeButton("X", Color.argb(210, 130, 42, 42), Color.argb(180, 230, 130, 130));
        closeX.setMinWidth(dp(28));
        closeX.setPadding(dp(8), dp(2), dp(8), dp(2));
        closeX.setOnClickListener(v -> setCheatMenuVisible(false));
        header.addView(closeX);
        card.addView(header);

        // Scrollable body for compact cheat rows
        ScrollView scroll = new ScrollView(this);
        scroll.setVerticalScrollBarEnabled(false);

        LinearLayout rows = new LinearLayout(this);
        rows.setOrientation(LinearLayout.VERTICAL);

        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rowLp.setMargins(0, 0, 0, dp(5));

        // 1. GONZOANDJON master cheat mode
        mBadgeGonzo = makeBadgeButton("OFF", Color.argb(180, 55, 62, 58), Color.argb(140, 150, 165, 155));
        LinearLayout rowGonzo = makeCheatRow("Cheat Mode", "GONZOANDJON · Master Switch", mBadgeGonzo);
        rowGonzo.setOnClickListener(v -> triggerCheat(CHEAT_CMD_GONZO));
        rows.addView(rowGonzo, rowLp);

        // 2. God Mode (Ctrl+I)
        mBadgeGod = makeBadgeButton("OFF", Color.argb(180, 55, 62, 58), Color.argb(140, 150, 165, 155));
        LinearLayout rowGod = makeCheatRow("God Mode", "Ctrl+I · Invincible Commandos", mBadgeGod);
        rowGod.setOnClickListener(v -> triggerCheat(CHEAT_CMD_GOD));
        rows.addView(rowGod, rowLp);

        // 3. Invisibility (Ctrl+V)
        mBadgeInvis = makeBadgeButton("OFF", Color.argb(180, 55, 62, 58), Color.argb(140, 150, 165, 155));
        LinearLayout rowInvis = makeCheatRow("Invisibility", "Ctrl+V · Enemies Ignore You", mBadgeInvis);
        rowInvis.setOnClickListener(v -> triggerCheat(CHEAT_CMD_INVISIBLE));
        rows.addView(rowInvis, rowLp);

        // 4. Teleport to Tap (Shift+X)
        mBadgeTp = makeBadgeButton("TAP", Color.argb(190, 48, 86, 128), Color.argb(160, 130, 185, 240));
        LinearLayout rowTp = makeCheatRow("Teleport", "Shift+X · Tap Map to Warp", mBadgeTp);
        rowTp.setOnClickListener(v -> {
            int state = safeGetCheatState();
            if ((state & CHEAT_BIT_IN_MISSION) == 0) return;
            boolean arming = (state & CHEAT_BIT_TELEPORT) == 0;
            triggerCheat(CHEAT_CMD_TELEPORT);
            if (arming) {
                // Clear conflicting touch modes and hide card so map is unobstructed for the warp tap
                mRmbMode = false;
                mPanMode = false;
                if (mRmbBtn != null) {
                    mRmbBtn.setText("LMB");
                    mRmbBtn.setBackground(makeRoundedBg(Color.argb(150, 35, 70, 115), Color.argb(120, 210, 225, 215), 5, 1));
                }
                if (mPanBtn != null) {
                    mPanBtn.setText("PAN");
                    mPanBtn.setBackground(makeRoundedBg(Color.argb(150, 55, 55, 75), Color.argb(120, 210, 225, 215), 5, 1));
                }
                setCheatMenuVisible(false);
            }
        });
        rows.addView(rowTp, rowLp);

        // 5. Show FPS (Ctrl+-)
        mBadgeFps = makeBadgeButton("OFF", Color.argb(180, 55, 62, 58), Color.argb(140, 150, 165, 155));
        LinearLayout rowFps = makeCheatRow("Show FPS", "Ctrl+- · Engine FPS Counter", mBadgeFps);
        rowFps.setOnClickListener(v -> triggerCheat(CHEAT_CMD_FPS));
        rows.addView(rowFps, rowLp);

        // 6. Switch Area (Home / End)
        LinearLayout areaBtns = new LinearLayout(this);
        areaBtns.setOrientation(LinearLayout.HORIZONTAL);
        mBtnAreaPrev = makeBadgeButton("< PREV", Color.argb(190, 58, 78, 92), Color.argb(150, 150, 180, 200));
        mBtnAreaPrev.setMinWidth(dp(48));
        mBtnAreaPrev.setOnClickListener(v -> triggerCheat(CHEAT_CMD_AREA_PREV));
        LinearLayout.LayoutParams prevLp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        prevLp.setMargins(0, 0, dp(4), 0);
        areaBtns.addView(mBtnAreaPrev, prevLp);

        mBtnAreaNext = makeBadgeButton("NEXT >", Color.argb(190, 58, 78, 92), Color.argb(150, 150, 180, 200));
        mBtnAreaNext.setMinWidth(dp(48));
        mBtnAreaNext.setOnClickListener(v -> triggerCheat(CHEAT_CMD_AREA_NEXT));
        areaBtns.addView(mBtnAreaNext);

        LinearLayout rowArea = makeCheatRow("Switch Area", "Home / End · Interior/Exterior", areaBtns);
        rows.addView(rowArea, rowLp);

        // 7. Win Mission (Ctrl+Shift+N) with 2-tap safety confirm
        mBtnWinMission = makeBadgeButton("WIN", Color.argb(195, 138, 62, 34), Color.argb(175, 235, 150, 105));
        LinearLayout rowWin = makeCheatRow("Complete Mission", "Ctrl+Shift+N · Instant Victory", mBtnWinMission);
        rowWin.setOnClickListener(v -> {
            int state = safeGetCheatState();
            if ((state & CHEAT_BIT_IN_MISSION) == 0) return;
            if (!mWinConfirmArmed) {
                mWinConfirmArmed = true;
                mUiHandler.removeCallbacks(mResetWinConfirm);
                mUiHandler.postDelayed(mResetWinConfirm, 3000);
                refreshCheatUi(true);
            } else {
                mWinConfirmArmed = false;
                mUiHandler.removeCallbacks(mResetWinConfirm);
                triggerCheat(CHEAT_CMD_WIN);
                setCheatMenuVisible(false);
            }
        });
        rows.addView(rowWin, rowLp);

        // Footer bar: Reset All OFF + Hide
        LinearLayout footer = new LinearLayout(this);
        footer.setOrientation(LinearLayout.HORIZONTAL);
        footer.setPadding(0, dp(2), 0, 0);

        TextView allOffBtn = makeBadgeButton("ALL OFF", Color.argb(195, 118, 44, 44), Color.argb(165, 220, 120, 120));
        allOffBtn.setOnClickListener(v -> {
            mWinConfirmArmed = false;
            mUiHandler.removeCallbacks(mResetWinConfirm);
            triggerCheat(CHEAT_CMD_ALL_OFF);
        });
        LinearLayout.LayoutParams fLp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
        fLp1.setMargins(0, 0, dp(6), 0);
        footer.addView(allOffBtn, fLp1);

        TextView hideBtn = makeBadgeButton("HIDE", Color.argb(190, 48, 68, 54), Color.argb(160, 140, 195, 150));
        hideBtn.setOnClickListener(v -> setCheatMenuVisible(false));
        footer.addView(hideBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f));

        rows.addView(footer);
        scroll.addView(rows);
        card.addView(scroll);

        card.setVisibility(View.GONE);
        return card;
    }

    private int safeGetCheatState() {
        try { return nativeGetCheatState(); } catch (Throwable ignored) { return 0; }
    }

    private void triggerCheat(int cmd) {
        try { nativeExecCheat(cmd); } catch (Throwable ignored) {}
        mUiHandler.postDelayed(() -> refreshCheatUi(true), 60);
    }

    private void setCheatMenuVisible(boolean visible) {
        mCheatMenuVisible = visible;
        if (!visible) {
            mWinConfirmArmed = false;
            mUiHandler.removeCallbacks(mResetWinConfirm);
        }
        if (mCheatPanel != null) {
            mCheatPanel.setVisibility(visible ? View.VISIBLE : View.GONE);
        }
        refreshCheatUi(true);
    }

    private void styleToggleBadge(TextView tv, boolean on, boolean enabled) {
        if (tv == null) return;
        tv.setText(on ? "ON" : "OFF");
        tv.setAlpha(enabled ? 1.0f : 0.45f);
        tv.setBackground(on
            ? makeRoundedBg(Color.argb(220, 36, 148, 76), Color.argb(220, 150, 245, 175), 5, 1)
            : makeRoundedBg(Color.argb(180, 52, 58, 54), Color.argb(135, 140, 152, 144), 5, 1));
    }

    private void refreshCheatUi(boolean force) {
        int mask = safeGetCheatState();
        if (!force && mask == mLastCheatMask) return;
        mLastCheatMask = mask;

        boolean inMission = (mask & CHEAT_BIT_IN_MISSION) != 0;
        boolean gonzo     = (mask & CHEAT_BIT_GONZO) != 0;
        boolean god       = (mask & CHEAT_BIT_GOD) != 0;
        boolean invis     = (mask & CHEAT_BIT_INVISIBLE) != 0;
        boolean fps       = (mask & CHEAT_BIT_FPS) != 0;
        boolean tpArmed   = (mask & CHEAT_BIT_TELEPORT) != 0;

        // Update compact right-edge CHT pill with active cheat initials (e.g. CHT·IV)
        if (mCheatPillBtn != null) {
            StringBuilder tag = new StringBuilder();
            if (god) tag.append('I');
            if (invis) tag.append('V');
            if (fps) tag.append('F');
            if (tpArmed) tag.append('X');
            boolean anyOn = gonzo || god || invis || fps || tpArmed;
            String label = tag.length() > 0 ? ("CHT:" + tag) : (gonzo ? "CHT:ON" : "CHT");
            mCheatPillBtn.setText(label);
            int bg = tpArmed
                ? Color.argb(205, 185, 120, 24)
                : (anyOn
                    ? Color.argb(195, 36, 138, 72)
                    : (mCheatMenuVisible
                        ? Color.argb(195, 128, 102, 34)
                        : Color.argb(150, 92, 74, 34)));
            mCheatPillBtn.setBackground(makeRoundedBg(bg, Color.argb(145, 225, 225, 200), 5, 1));
        }

        // Show top-center Teleport Armed banner whenever teleport is armed and panel is hidden
        if (mTeleportBanner != null) {
            mTeleportBanner.setVisibility((tpArmed && !mCheatMenuVisible) ? View.VISIBLE : View.GONE);
        }

        if (mCheatStatusTag != null) {
            mCheatStatusTag.setText(inMission ? "IN MISSION" : "MENU");
            mCheatStatusTag.setBackground(makeRoundedBg(
                inMission ? Color.argb(195, 34, 118, 66) : Color.argb(170, 62, 68, 64),
                0, 4, 0));
        }

        styleToggleBadge(mBadgeGonzo, gonzo, true);
        styleToggleBadge(mBadgeGod, god, true);
        styleToggleBadge(mBadgeInvis, invis, true);
        styleToggleBadge(mBadgeFps, fps, inMission);

        if (mBadgeTp != null) {
            mBadgeTp.setText(tpArmed ? "ARMED" : "TAP");
            mBadgeTp.setAlpha(inMission ? 1.0f : 0.45f);
            mBadgeTp.setBackground(tpArmed
                ? makeRoundedBg(Color.argb(225, 195, 124, 24), Color.argb(230, 255, 220, 120), 5, 1)
                : makeRoundedBg(Color.argb(190, 48, 86, 128), Color.argb(160, 130, 185, 240), 5, 1));
        }
        if (mBtnAreaPrev != null) mBtnAreaPrev.setAlpha(inMission ? 1.0f : 0.45f);
        if (mBtnAreaNext != null) mBtnAreaNext.setAlpha(inMission ? 1.0f : 0.45f);

        if (mBtnWinMission != null) {
            mBtnWinMission.setAlpha(inMission ? 1.0f : 0.45f);
            mBtnWinMission.setText(mWinConfirmArmed ? "SURE?" : "WIN");
            mBtnWinMission.setBackground(mWinConfirmArmed
                ? makeRoundedBg(Color.argb(235, 200, 42, 32), Color.argb(240, 255, 190, 120), 5, 1)
                : makeRoundedBg(Color.argb(195, 138, 62, 34), Color.argb(175, 235, 150, 105), 5, 1));
        }
    }

    private void attachTacticalOverlay() {
        if (!(mLayout instanceof ViewGroup)) return;
        FrameLayout overlayRoot = new FrameLayout(this);
        overlayRoot.setLayoutParams(new ViewGroup.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        mOverlay = new TacticalOverlayView(this);
        mOverlay.setVisibility(mTacticalVisible ? View.VISIBLE : View.GONE);
        overlayRoot.addView(mOverlay, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Top-right HUD pill bar in a clean vertical LinearLayout (zero overlap in any mode)
        LinearLayout pillCol = new LinearLayout(this);
        pillCol.setOrientation(LinearLayout.VERTICAL);
        pillCol.setGravity(Gravity.END);

        LinearLayout.LayoutParams pillLp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        pillLp.setMargins(0, 0, 0, 6);

        final TextView toggleBtn = makePill(mTacticalVisible ? "HUD: ON" : "HUD", Color.argb(150, 24, 58, 42));
        toggleBtn.setOnClickListener(v -> {
            mTacticalVisible = !mTacticalVisible;
            mOverlay.setVisibility(mTacticalVisible ? View.VISIBLE : View.GONE);
            toggleBtn.setText(mTacticalVisible ? "HUD: ON" : "HUD");
        });
        pillCol.addView(toggleBtn, pillLp);

        // Native aspect switcher pill: cycles 4:3 -> 16:9 -> FULL live at any time!
        final TextView aspectBtn = makePill(ASPECT_LABELS[mDisplayAspect], ASPECT_COLORS[mDisplayAspect]);
        aspectBtn.setOnClickListener(v -> {
            mDisplayAspect = (mDisplayAspect + 1) % 3;
            aspectBtn.setText(ASPECT_LABELS[mDisplayAspect]);
            aspectBtn.setBackground(makeRoundedBg(ASPECT_COLORS[mDisplayAspect], Color.argb(120, 210, 225, 215), 5, 1));
            getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
                .edit().putInt(KEY_DISPLAY_ASPECT, mDisplayAspect).apply();
            try { nativeSetDisplayAspect(mDisplayAspect); } catch (Throwable ignored) {}
        });
        pillCol.addView(aspectBtn, pillLp);

        // Official Cheats Menu toggle pill
        mCheatPillBtn = makePill("CHT", Color.argb(150, 92, 74, 34));
        mCheatPillBtn.setOnClickListener(v -> setCheatMenuVisible(!mCheatMenuVisible));
        pillCol.addView(mCheatPillBtn, pillLp);

        // LMB / RMB click mode toggle
        mRmbBtn = makePill("LMB", Color.argb(150, 35, 70, 115));
        mPanBtn = makePill("PAN", Color.argb(150, 55, 55, 75));
        mRmbBtn.setOnClickListener(v -> {
            mRmbMode = !mRmbMode;
            if (mRmbMode) {
                mPanMode = false;
                mPanBtn.setText("PAN");
                mPanBtn.setBackground(makeRoundedBg(Color.argb(150, 55, 55, 75), Color.argb(120, 210, 225, 215), 5, 1));
                try { nativeSetPanMode(false); } catch (Throwable ignored) {}
            }
            mRmbBtn.setText(mRmbMode ? "RMB" : "LMB");
            mRmbBtn.setBackground(makeRoundedBg(
                mRmbMode ? Color.argb(190, 165, 60, 35) : Color.argb(150, 35, 70, 115),
                Color.argb(120, 210, 225, 215), 5, 1));
            try { nativeSetRmbMode(mRmbMode); } catch (Throwable ignored) {}
        });
        pillCol.addView(mRmbBtn, pillLp);

        // Camera PAN drag toggle
        mPanBtn.setOnClickListener(v -> {
            mPanMode = !mPanMode;
            if (mPanMode) {
                mRmbMode = false;
                mRmbBtn.setText("LMB");
                mRmbBtn.setBackground(makeRoundedBg(Color.argb(150, 35, 70, 115), Color.argb(120, 210, 225, 215), 5, 1));
                try { nativeSetRmbMode(false); } catch (Throwable ignored) {}
            }
            mPanBtn.setText(mPanMode ? "PAN: ON" : "PAN");
            mPanBtn.setBackground(makeRoundedBg(
                mPanMode ? Color.argb(190, 145, 105, 25) : Color.argb(150, 55, 55, 75),
                Color.argb(120, 210, 225, 215), 5, 1));
            try { nativeSetPanMode(mPanMode); } catch (Throwable ignored) {}
        });
        pillCol.addView(mPanBtn, pillLp);

        // ESC button
        final TextView escBtn = makePill("ESC", Color.argb(150, 95, 30, 30));
        escBtn.setOnTouchListener((v, ev) -> {
            if (ev.getActionMasked() == MotionEvent.ACTION_DOWN) {
                try { nativeSetKey(0x1B, 0x01, true); } catch (Throwable ignored) {}
            } else if (ev.getActionMasked() == MotionEvent.ACTION_UP || ev.getActionMasked() == MotionEvent.ACTION_CANCEL) {
                try { nativeSetKey(0x1B, 0x01, false); } catch (Throwable ignored) {}
            }
            return true;
        });
        pillCol.addView(escBtn, new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        FrameLayout.LayoutParams colLp = new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        colLp.gravity = Gravity.TOP | Gravity.END;
        // Start below Commandos 2's top-right Camera/Map/Objectives HUD (~275px in FULL 20:9 mode)
        colLp.setMargins(0, 286, 12, 0);
        overlayRoot.addView(pillCol, colLp);

        // Compact floating Official Cheats Overlay card (toggleable via CHT pill or X/HIDE)
        mCheatPanel = buildCheatPanel();
        FrameLayout.LayoutParams panelLp = new FrameLayout.LayoutParams(
            dp(268), ViewGroup.LayoutParams.WRAP_CONTENT);
        panelLp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        panelLp.setMargins(dp(8), dp(8), dp(8), dp(8));
        overlayRoot.addView(mCheatPanel, panelLp);

        // Small non-blocking Teleport Armed banner at top-center (tap to cancel)
        mTeleportBanner = new TextView(this);
        mTeleportBanner.setText("TELEPORT (Shift+X): TAP MAP  ·  TAP HERE TO CANCEL");
        mTeleportBanner.setTextColor(Color.WHITE);
        mTeleportBanner.setTextSize(10.5f);
        mTeleportBanner.setTypeface(Typeface.DEFAULT_BOLD);
        mTeleportBanner.setPadding(dp(12), dp(6), dp(12), dp(6));
        mTeleportBanner.setBackground(makeRoundedBg(
            Color.argb(225, 178, 108, 18), Color.argb(235, 255, 224, 120), 14, 1));
        mTeleportBanner.setVisibility(View.GONE);
        mTeleportBanner.setOnClickListener(v -> triggerCheat(CHEAT_CMD_TELEPORT));
        FrameLayout.LayoutParams tpLp = new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tpLp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        tpLp.setMargins(0, dp(8), 0, 0);
        overlayRoot.addView(mTeleportBanner, tpLp);

        mLayout.addView(overlayRoot);
        refreshCheatUi(true);
    }

    private static final class BtnSpec {
        final String label;
        final int vk;
        final int sc;
        final int color;
        final boolean toggle;
        final RectF rect = new RectF();
        boolean pressed = false;
        boolean toggled = false;

        BtnSpec(String label, int vk, int sc, int color, boolean toggle) {
            this.label = label;
            this.vk = vk;
            this.sc = sc;
            this.color = color;
            this.toggle = toggle;
        }
    }

    private static final class TacticalOverlayView extends View {
        private final Paint mFill = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint mStroke = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint mText = new Paint(Paint.ANTI_ALIAS_FLAG);

        // Left side: modifiers & tactical actions (Ctrl, Shift, Alt, Tab, Space)
        // Right edge: Commando hotkeys 1-9
        private final BtnSpec[] mBtns = new BtnSpec[] {
            new BtnSpec("CTRL",  0x11, 0x1D, Color.rgb(45, 95, 145), true),
            new BtnSpec("SHIFT", 0x10, 0x2A, Color.rgb(45, 120, 95), true),
            new BtnSpec("ALT",   0x12, 0x38, Color.rgb(125, 85, 40), true),
            new BtnSpec("TAB",   0x09, 0x0F, Color.rgb(85, 75, 130), false),
            new BtnSpec("SPACE", 0x20, 0x39, Color.rgb(135, 55, 55), false),
            // Commando hotkeys 1..9
            new BtnSpec("1", '1', 0x02, Color.rgb(55, 85, 55), false),
            new BtnSpec("2", '2', 0x03, Color.rgb(55, 85, 55), false),
            new BtnSpec("3", '3', 0x04, Color.rgb(55, 85, 55), false),
            new BtnSpec("4", '4', 0x05, Color.rgb(55, 85, 55), false),
            new BtnSpec("5", '5', 0x06, Color.rgb(55, 85, 55), false),
            new BtnSpec("6", '6', 0x07, Color.rgb(55, 85, 55), false),
            new BtnSpec("7", '7', 0x08, Color.rgb(55, 85, 55), false),
            new BtnSpec("8", '8', 0x09, Color.rgb(55, 85, 55), false),
            new BtnSpec("9", '9', 0x0A, Color.rgb(55, 85, 55), false),
        };

        TacticalOverlayView(Context ctx) {
            super(ctx);
            mStroke.setStyle(Paint.Style.STROKE);
            mStroke.setStrokeWidth(2.5f);
            mText.setColor(Color.WHITE);
            mText.setTextAlign(Paint.Align.CENTER);
        }

        @Override
        protected void onSizeChanged(int w, int h, int oldw, int oldh) {
            float m = 14f;
            // Left pillarbox column: CTRL, SHIFT, ALT, TAB, SPACE
            float bw = Math.max(96f, Math.min(138f, w * 0.065f));
            float bh = Math.max(66f, Math.min(86f, h * 0.08f));
            float gap = 12f;
            float y0 = h * 0.14f;
            for (int i = 0; i < 5; ++i) {
                float top = y0 + i * (bh + gap);
                mBtns[i].rect.set(m, top, m + bw, top + bh);
            }
            // Right edge 2-column grid (below pill bar) for Commando hotkeys 1..9
            float nbw = Math.max(58f, Math.min(72f, w * 0.034f));
            float nbh = Math.max(50f, Math.min(60f, h * 0.054f));
            float ngap = 6f;
            float rx1 = w - m - nbw;
            float rx0 = rx1 - ngap - nbw;
            float ry0 = Math.max(635f, h * 0.59f);
            for (int k = 0; k < 9; ++k) {
                int col = k % 2;
                int row = k / 2;
                float left = (col == 0) ? rx0 : rx1;
                float top = ry0 + row * (nbh + ngap);
                mBtns[5 + k].rect.set(left, top, left + nbw, top + nbh);
            }
            mText.setTextSize(bh * 0.30f);
        }

        @Override
        protected void onDraw(Canvas c) {
            for (BtnSpec b : mBtns) {
                boolean active = b.pressed || b.toggled;
                mFill.setColor(active
                    ? Color.argb(200, Color.red(b.color), Color.green(b.color), Color.blue(b.color))
                    : Color.argb(105, Color.red(b.color), Color.green(b.color), Color.blue(b.color)));
                mStroke.setColor(active ? Color.WHITE : Color.argb(170, 210, 225, 220));
                c.drawRoundRect(b.rect, 14f, 14f, mFill);
                c.drawRoundRect(b.rect, 14f, 14f, mStroke);
                c.drawText(b.label, b.rect.centerX(),
                    b.rect.centerY() - (mText.descent() + mText.ascent()) * 0.5f, mText);
            }
        }

        @Override
        public boolean onTouchEvent(MotionEvent ev) {
            int action = ev.getActionMasked();
            int idx = ev.getActionIndex();
            float x = ev.getX(idx), y = ev.getY(idx);

            if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
                for (BtnSpec b : mBtns) {
                    if (b.rect.contains(x, y)) {
                        if (b.toggle) {
                            b.toggled = !b.toggled;
                            try { nativeSetKey(b.vk, b.sc, b.toggled); } catch (Throwable ignored) {}
                        } else {
                            b.pressed = true;
                            try { nativeSetKey(b.vk, b.sc, true); } catch (Throwable ignored) {}
                        }
                        invalidate();
                        return true;
                    }
                }
                return false; // Pass through directly to SDL game viewport!
            }
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP || action == MotionEvent.ACTION_CANCEL) {
                boolean changed = false;
                for (BtnSpec b : mBtns) {
                    if (!b.toggle && b.pressed) {
                        b.pressed = false;
                        try { nativeSetKey(b.vk, b.sc, false); } catch (Throwable ignored) {}
                        changed = true;
                    }
                }
                if (changed) invalidate();
                return changed;
            }
            return false;
        }
    }
}
