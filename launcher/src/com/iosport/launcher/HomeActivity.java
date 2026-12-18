package com.iosport.launcher;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.FeatureInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.StatFs;
import android.provider.Settings;
import android.system.Os;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.util.Locale;

public final class HomeActivity extends Activity {
    private static final String IDROID_PKG = "dev.idroid.panel";
    private static final String IDROID_ACTIVITY = "dev.idroid.panel.MainActivity";
    private static final String PREFS = "iosport_prefs";
    private static final String KEY_AUTO_BOOT = "auto_boot";

    private final Handler handler = new Handler(Looper.getMainLooper());
    private TextView bannerText;
    private View bannerCard;
    private Button cancelBtn;
    private TextView statusText;
    private Switch autoBootSwitch;

    private boolean sessionCancelled = false;
    private int countdownSec = 0;

    private final Runnable tickRunnable = new Runnable() {
        @Override
        public void run() {
            if (sessionCancelled || !isAutoBootEnabled() || !isIdroidInstalled()) {
                hideBanner();
                return;
            }
            if (countdownSec <= 0) {
                hideBanner();
                launchIdroid();
                return;
            }
            bannerText.setText("Launching iOS (iDroid) in " + countdownSec + "s... Tap Cancel to stay");
            countdownSec--;
            handler.postDelayed(this, 1000L);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        buildUi();
    }

    @Override
    protected void onResume() {
        super.onResume();
        refreshStatus();
        if (isAutoBootEnabled() && !sessionCancelled && isIdroidInstalled()) {
            startCountdown();
        } else {
            hideBanner();
        }
    }

    @Override
    protected void onPause() {
        super.onPause();
        handler.removeCallbacks(tickRunnable);
    }

    private void buildUi() {
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.parseColor("#0B0F17"));
        scroll.setFillViewport(true);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(20);
        root.setPadding(pad, dp(42), pad, dp(28));
        scroll.addView(root);

        TextView title = new TextView(this);
        title.setText("iOSPort DSU — Xiaomi 14 (houji)");
        title.setTextColor(Color.WHITE);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);

        TextView subtitle = new TextView(this);
        subtitle.setText("Boot-to-iOS Host Shell • Linux + iDroid v0.10 (iOS 27.2.1)");
        subtitle.setTextColor(Color.parseColor("#8B949E"));
        subtitle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        subtitle.setPadding(0, dp(4), 0, dp(16));
        root.addView(subtitle);

        // Countdown banner
        LinearLayout banner = new LinearLayout(this);
        banner.setOrientation(LinearLayout.VERTICAL);
        banner.setBackground(roundedBox("#132A4A", "#1F6FEB"));
        banner.setPadding(dp(14), dp(12), dp(14), dp(12));
        LinearLayout.LayoutParams bannerLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        bannerLp.bottomMargin = dp(14);
        banner.setLayoutParams(bannerLp);
        bannerCard = banner;

        bannerText = new TextView(this);
        bannerText.setTextColor(Color.parseColor("#DCEBFF"));
        bannerText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        bannerText.setTypeface(Typeface.DEFAULT_BOLD);
        banner.addView(bannerText);

        cancelBtn = makeButton("Cancel / Stay in Launcher", "#30363D", v -> {
            sessionCancelled = true;
            handler.removeCallbacks(tickRunnable);
            hideBanner();
        });
        LinearLayout.LayoutParams cancelLp = (LinearLayout.LayoutParams) cancelBtn.getLayoutParams();
        cancelLp.topMargin = dp(10);
        cancelLp.bottomMargin = 0;
        banner.addView(cancelBtn);
        root.addView(banner);

        // Primary Launch button
        root.addView(makeButton("Launch iOS (iDroid)", "#0A84FF", v -> {
            sessionCancelled = true;
            handler.removeCallbacks(tickRunnable);
            launchIdroid();
        }));

        // Auto-boot toggle row
        LinearLayout toggleRow = new LinearLayout(this);
        toggleRow.setOrientation(LinearLayout.HORIZONTAL);
        toggleRow.setGravity(Gravity.CENTER_VERTICAL);
        toggleRow.setBackground(roundedBox("#161B22", "#30363D"));
        toggleRow.setPadding(dp(14), dp(10), dp(14), dp(10));
        LinearLayout.LayoutParams toggleLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        toggleLp.bottomMargin = dp(14);
        toggleRow.setLayoutParams(toggleLp);

        TextView toggleLabel = new TextView(this);
        toggleLabel.setText("Auto-boot iOS on Home / Startup");
        toggleLabel.setTextColor(Color.WHITE);
        toggleLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        toggleLabel.setLayoutParams(new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        toggleRow.addView(toggleLabel);

        autoBootSwitch = new Switch(this);
        autoBootSwitch.setChecked(isAutoBootEnabled());
        autoBootSwitch.setOnCheckedChangeListener((btn, checked) -> {
            prefs().edit().putBoolean(KEY_AUTO_BOOT, checked).apply();
            if (!checked) {
                sessionCancelled = true;
                handler.removeCallbacks(tickRunnable);
                hideBanner();
            }
        });
        toggleRow.addView(autoBootSwitch);
        root.addView(toggleRow);

        // Hardware & DSU Dashboard card
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(roundedBox("#161B22", "#30363D"));
        card.setPadding(dp(14), dp(14), dp(14), dp(14));
        LinearLayout.LayoutParams cardLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        cardLp.bottomMargin = dp(16);
        card.setLayoutParams(cardLp);

        TextView cardTitle = new TextView(this);
        cardTitle.setText("Hardware & DSU Diagnostics");
        cardTitle.setTextColor(Color.parseColor("#58A6FF"));
        cardTitle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        cardTitle.setTypeface(Typeface.DEFAULT_BOLD);
        cardTitle.setPadding(0, 0, 0, dp(8));
        card.addView(cardTitle);

        statusText = new TextView(this);
        statusText.setTextColor(Color.parseColor("#C9D1D9"));
        statusText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        statusText.setTypeface(Typeface.MONOSPACE);
        statusText.setLineSpacing(dp(3), 1f);
        card.addView(statusText);
        root.addView(card);

        // Action buttons
        root.addView(makeButton("Wi-Fi Settings", "#21262D",
                v -> openIntent(new Intent(Settings.ACTION_WIFI_SETTINGS))));
        root.addView(makeButton("Mobile Network (4G/5G)", "#21262D",
                v -> openIntent(new Intent(Settings.ACTION_WIRELESS_SETTINGS))));
        root.addView(makeButton("Android Settings", "#21262D",
                v -> openIntent(new Intent(Settings.ACTION_SETTINGS))));
        root.addView(makeButton("Default Home App", "#21262D",
                v -> openIntent(new Intent(Settings.ACTION_HOME_SETTINGS))));
        root.addView(makeButton("iDroid App Info", "#21262D", v -> {
            Intent i = new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS);
            i.setData(Uri.parse("package:" + IDROID_PKG));
            openIntent(i);
        }));

        setContentView(scroll);
    }

    private void startCountdown() {
        handler.removeCallbacks(tickRunnable);
        countdownSec = 2;
        bannerCard.setVisibility(View.VISIBLE);
        handler.post(tickRunnable);
    }

    private void hideBanner() {
        if (bannerCard != null) {
            bannerCard.setVisibility(View.GONE);
        }
    }

    private void refreshStatus() {
        String soc = Build.VERSION.SDK_INT >= 31 ? Build.SOC_MODEL : "unknown";
        String abis = String.join(", ", Build.SUPPORTED_64_BIT_ABIS);
        String kernel = Os.uname().release;

        String vulkan = "not found";
        for (FeatureInfo fi : getPackageManager().getSystemAvailableFeatures()) {
            if (PackageManager.FEATURE_VULKAN_HARDWARE_VERSION.equals(fi.name)) {
                int major = (fi.version >> 22) & 0x3ff;
                int minor = (fi.version >> 12) & 0x3ff;
                int patch = fi.version & 0xfff;
                vulkan = major + "." + minor + "." + patch;
                break;
            }
        }

        float maxHz = 0f;
        Display display = getDisplay();
        if (display == null) {
            display = getWindowManager().getDefaultDisplay();
        }
        if (display != null) {
            for (Display.Mode m : display.getSupportedModes()) {
                if (m.getRefreshRate() > maxHz) {
                    maxHz = m.getRefreshRate();
                }
            }
        }

        ActivityManager am = getSystemService(ActivityManager.class);
        ActivityManager.MemoryInfo mi = new ActivityManager.MemoryInfo();
        am.getMemoryInfo(mi);
        double totalRamGb = mi.totalMem / 1e9;
        double availRamGb = mi.availMem / 1e9;

        StatFs stat = new StatFs(Environment.getDataDirectory().getPath());
        double freeStorageGb = stat.getAvailableBytes() / 1e9;

        String phantomGlobal = Settings.Global.getString(
                getContentResolver(), "settings_enable_monitor_phantom_procs");
        String phantomProp = getProp("persist.sys.fflag.override.settings_enable_monitor_phantom_procs");
        String phantomStatus;
        if ("false".equalsIgnoreCase(phantomGlobal) || "0".equals(phantomGlobal)
                || "false".equalsIgnoreCase(phantomProp) || "0".equals(phantomProp)) {
            phantomStatus = "DISABLED (OK)";
        } else {
            phantomStatus = "ON (global=" + phantomGlobal + ", prop=" + phantomProp + ")";
        }

        String idroidInfo;
        if (isIdroidInstalled()) {
            String ver = "?";
            try {
                PackageInfo pi = getPackageManager().getPackageInfo(IDROID_PKG, 0);
                ver = pi.versionName;
            } catch (Exception ignored) { }
            PowerManager pm = getSystemService(PowerManager.class);
            boolean idleExempt = pm != null && pm.isIgnoringBatteryOptimizations(IDROID_PKG);
            idroidInfo = "INSTALLED (v" + ver + ") | BatteryExempt=" + idleExempt;
        } else {
            idroidInfo = "NOT INSTALLED";
        }

        String sb = String.format(Locale.ROOT,
                "Device    : %s (%s)\n"
                        + "SoC / ABI : %s [%s]\n"
                        + "Kernel    : %s\n"
                        + "Vulkan    : %s | Max Refresh: %.0f Hz\n"
                        + "RAM       : %.1f / %.1f GB free\n"
                        + "Data Free : %.1f GB\n"
                        + "Phantom   : %s\n"
                        + "iDroid    : %s",
                Build.MODEL, Build.DEVICE,
                soc, abis,
                kernel,
                vulkan, maxHz,
                availRamGb, totalRamGb,
                freeStorageGb,
                phantomStatus,
                idroidInfo);
        statusText.setText(sb);
    }

    private void launchIdroid() {
        try {
            Intent intent = new Intent(Intent.ACTION_MAIN);
            intent.setComponent(new ComponentName(IDROID_PKG, IDROID_ACTIVITY));
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            startActivity(intent);
        } catch (Exception e) {
            Toast.makeText(this, "Cannot launch iDroid: " + e.getMessage(), Toast.LENGTH_LONG).show();
        }
    }

    private void openIntent(Intent intent) {
        try {
            sessionCancelled = true;
            handler.removeCallbacks(tickRunnable);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            startActivity(intent);
        } catch (Exception e) {
            Toast.makeText(this, "Activity unavailable: " + e.getMessage(), Toast.LENGTH_SHORT).show();
        }
    }

    private boolean isIdroidInstalled() {
        try {
            getPackageManager().getPackageInfo(IDROID_PKG, 0);
            return true;
        } catch (Exception e) {
            return false;
        }
    }

    private SharedPreferences prefs() {
        return getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    private boolean isAutoBootEnabled() {
        return prefs().getBoolean(KEY_AUTO_BOOT, true);
    }

    private static String getProp(String key) {
        try {
            Process p = new ProcessBuilder("/system/bin/getprop", key)
                    .redirectErrorStream(true).start();
            try (BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream()))) {
                String line = r.readLine();
                return line == null || line.trim().isEmpty() ? "unset" : line.trim();
            } finally {
                p.destroy();
            }
        } catch (Exception e) {
            return "err";
        }
    }

    private Button makeButton(String label, String bgHex, View.OnClickListener listener) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setTextColor(Color.WHITE);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14.5f);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setBackground(roundedBox(bgHex, "#30363D"));
        b.setPadding(dp(14), dp(12), dp(14), dp(12));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(10);
        b.setLayoutParams(lp);
        b.setOnClickListener(listener);
        return b;
    }

    private GradientDrawable roundedBox(String fillHex, String strokeHex) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(Color.parseColor(fillHex));
        d.setStroke(dp(1), Color.parseColor(strokeHex));
        d.setCornerRadius(dp(10));
        return d;
    }

    private int dp(int v) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }
}
