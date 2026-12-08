package com.xiaomi.sheng.extdisplay;

import android.app.Activity;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.Settings;
import android.service.quicksettings.TileService;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

public class MainActivity extends Activity {
    private static final long OPTIMISTIC_HOLD_MS = 900L;

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private StateStore.BrightnessThrottle mBrightnessThrottle;
    private M3Theme mTheme;

    private TextView mStatusBadge;
    private TextView mStatusDetail;
    private TextView mRestoreBanner;

    private final Map<String, View> mModeCards = new LinkedHashMap<>();
    private final Map<String, FrameLayout> mModeIconBadges = new LinkedHashMap<>();
    private final Map<String, ModeIconView> mModeIcons = new LinkedHashMap<>();
    private final Map<String, TextView> mModeTitles = new LinkedHashMap<>();
    private final Map<String, TextView> mModeDescs = new LinkedHashMap<>();
    private final Map<String, TextView> mModeChecks = new LinkedHashMap<>();

    // Desktop Windowing toggle card (synced bidirectionally with DesktopModeTileService & helper)
    private LinearLayout mDesktopCard;
    private FrameLayout mDesktopIconBadge;
    private OsdIconView mDesktopIcon;
    private TextView mDesktopTitle;
    private TextView mDesktopDesc;
    private FrameLayout mDesktopSwitchTrack;
    private View mDesktopSwitchThumb;
    private Boolean mOptimisticDesktop = null;
    private long mOptimisticDesktopUntilMs = 0L;

    // Item 1: Primary display selector (Extend mode)
    private LinearLayout mPrimarySegTrack;
    private LinearLayout mPrimaryInternalBtn;
    private OsdIconView mPrimaryInternalIcon;
    private TextView mPrimaryInternalLabel;
    private LinearLayout mPrimaryExternalBtn;
    private OsdIconView mPrimaryExternalIcon;
    private TextView mPrimaryExternalLabel;
    private TextView mPrimaryHint;
    private String mOptimisticPrimary = null;
    private long mOptimisticPrimaryUntilMs = 0L;

    // Item 3: External monitor brightness slider
    private LinearLayout mBrightnessCard;
    private FrameLayout mBrightnessIconBadge;
    private OsdIconView mBrightnessIcon;
    private TextView mBrightnessMonitorTitle;
    private TextView mBrightnessBackendBadge;
    private TextView mBrightnessValueText;
    private M3SliderView mBrightnessSlider;
    private TextView mBrightnessHint;
    private boolean mDraggingBrightness = false;
    private int mLocalBrightness = 100;
    private long mLastUserBrightnessMs = 0L;

    // Dynamic resolution & refresh-rate selector (adapts to any external monitor & dock)
    private static final long TARGET_MODE_OPTIMISTIC_HOLD_MS = 1800L;
    private LinearLayout mOutputSpecCard;
    private TextView mOutputSpecTitle;
    private TextView mOutputSpecSubtitle;
    private TextView mAutoBestPill;
    private LinearLayout mOutputSelectorsWrap;
    private LinearLayout mResPillRow;
    private LinearLayout mHzPillRow;
    private TextView mOutputHint;
    private final Map<String, TextView> mResPills = new LinkedHashMap<>();
    private final Map<Integer, TextView> mHzPills = new LinkedHashMap<>();
    private String mLastResListKey = "";
    private String mLastHzListKey = "";
    private String mSelectedResForHz = "";
    private String mOptimisticTargetMode = null;
    private long mOptimisticTargetModeUntilMs = 0L;

    private final BroadcastReceiver mLocalReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            refreshUi();
        }
    };

    private final Runnable mPollRefresh = new Runnable() {
        @Override
        public void run() {
            refreshUi();
            mHandler.postDelayed(this, 1000);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        mBrightnessThrottle = new StateStore.BrightnessThrottle(this);
        if (maybeForwardWinP(getIntent())) {
            return;
        }
        rebuildUi();
        StateStore.writeCommand(this, null, null, "refresh_state");
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        rebuildUi();
    }

    private void rebuildUi() {
        mTheme = new M3Theme(this);
        mModeCards.clear();
        mModeIconBadges.clear();
        mModeIcons.clear();
        mModeTitles.clear();
        mModeDescs.clear();
        mModeChecks.clear();
        mResPills.clear();
        mHzPills.clear();
        mLastResListKey = "";
        mLastHzListKey = "";
        getWindow().setStatusBarColor(mTheme.surface);
        getWindow().setNavigationBarColor(mTheme.surface);
        setContentView(buildContentView());
        WindowInsetsController wic = getWindow().getInsetsController();
        if (wic != null) {
            int lightFlags = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                    | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
            wic.setSystemBarsAppearance(mTheme.dark ? 0 : lightFlags, lightFlags);
        }
        refreshUi();
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        if (maybeForwardWinP(intent)) {
            return;
        }
        refreshUi();
    }

    private boolean maybeForwardWinP(Intent intent) {
        if (intent != null && StateStore.ACTION_WIN_P.equals(intent.getAction())) {
            Intent winp = new Intent(this, WinPActivity.class);
            winp.setAction(StateStore.ACTION_WIN_P);
            winp.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT);
            if (intent.getExtras() != null) {
                winp.putExtras(intent.getExtras());
            }
            startActivity(winp);
            finish();
            overridePendingTransition(0, 0);
            return true;
        }
        return false;
    }

    @Override
    protected void onResume() {
        super.onResume();
        IntentFilter filter = new IntentFilter();
        filter.addAction(StateStore.ACTION_STATE_CHANGED);
        filter.addAction(StateStore.ACTION_DESKTOP_MODE_CHANGED);
        registerReceiver(mLocalReceiver, filter, Context.RECEIVER_EXPORTED);
        refreshUi();
        mHandler.postDelayed(mPollRefresh, 600);
    }

    @Override
    protected void onPause() {
        super.onPause();
        mHandler.removeCallbacks(mPollRefresh);
        if (mBrightnessThrottle != null) {
            mBrightnessThrottle.reset();
        }
        try {
            unregisterReceiver(mLocalReceiver);
        } catch (Exception ignored) {
        }
    }

    private View buildContentView() {
        LinearLayout outer = new LinearLayout(this);
        outer.setOrientation(LinearLayout.VERTICAL);
        outer.setBackgroundColor(mTheme.surface);
        outer.setGravity(Gravity.CENTER_HORIZONTAL);
        outer.setLayoutParams(new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(20), dp(14), dp(20), dp(16));

        int maxColWidth = Math.min(dp(640), getResources().getDisplayMetrics().widthPixels);
        outer.addView(root, new LinearLayout.LayoutParams(
                maxColWidth, ViewGroup.LayoutParams.MATCH_PARENT));

        outer.setOnApplyWindowInsetsListener((v, insets) -> {
            android.graphics.Insets bars = insets.getInsets(
                    WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            if (isInMultiWindowMode()) {
                v.setPadding(0, 0, 0, 0);
            } else {
                v.setPadding(bars.left, bars.top, bars.right, bars.bottom);
            }
            return insets;
        });

        // M3 Expressive Top App Bar: circular tonal back button + Title + Status Pill
        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        TextView backBtn = new TextView(this);
        backBtn.setText("←");
        backBtn.setTextColor(mTheme.onSurface);
        backBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        backBtn.setGravity(Gravity.CENTER);
        backBtn.setBackground(M3Theme.rippleShape(
                mTheme.surfaceContainerHigh, mTheme.rippleColorOn(mTheme.onSurface),
                dp(999), 0, 0));
        backBtn.setOnClickListener(v -> finish());
        LinearLayout.LayoutParams backLp = new LinearLayout.LayoutParams(dp(40), dp(40));
        backLp.rightMargin = dp(14);
        header.addView(backBtn, backLp);

        TextView title = new TextView(this);
        title.setText(R.string.settings_entry_title);
        title.setTextColor(mTheme.onSurface);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        title.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        header.addView(title, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        mStatusBadge = new TextView(this);
        mStatusBadge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        mStatusBadge.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mStatusBadge.setPadding(dp(12), dp(5), dp(12), dp(5));
        header.addView(mStatusBadge);
        root.addView(header);

        mStatusDetail = new TextView(this);
        mStatusDetail.setTextColor(mTheme.onSurfaceVariant);
        mStatusDetail.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        LinearLayout.LayoutParams detailLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        detailLp.topMargin = dp(10);
        detailLp.bottomMargin = dp(14);
        root.addView(mStatusDetail, detailLp);

        // M3 Error Container Banner (only visible when internal screen is OFF)
        TextView restoreBtn = new TextView(this);
        restoreBtn.setText("平板屏幕已关闭 · 点击立即恢复平板屏幕");
        restoreBtn.setTextColor(mTheme.onErrorContainer);
        restoreBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        restoreBtn.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        restoreBtn.setGravity(Gravity.CENTER);
        restoreBtn.setPadding(dp(16), dp(12), dp(16), dp(12));
        restoreBtn.setBackground(M3Theme.rippleShape(
                mTheme.errorContainer, mTheme.rippleColorOn(mTheme.onErrorContainer),
                dp(20), 0, 0));
        restoreBtn.setOnClickListener(v -> {
            StateStore.writeCommand(this, StateStore.MODE_EXTEND, null, "restore_internal");
            Toast.makeText(this, "正在恢复平板屏幕…", Toast.LENGTH_SHORT).show();
            mHandler.postDelayed(this::refreshUi, 600);
        });
        LinearLayout.LayoutParams restoreLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        restoreLp.bottomMargin = dp(12);
        restoreBtn.setVisibility(View.GONE);
        mRestoreBanner = restoreBtn;
        root.addView(restoreBtn, restoreLp);

        // Scrollable M3 content area (weight=1 so footer is always pinned with zero clipping)
        ScrollView sv = new ScrollView(this);
        sv.setOverScrollMode(View.OVER_SCROLL_NEVER);
        LinearLayout list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);
        sv.addView(list);

        // 0. Section: 桌面窗口模式 (On-demand Desktop Windowing toggle synced with QS Tile)
        list.addView(buildSectionLabel("桌面窗口模式"), sectionLabelLp(0, 8));
        list.addView(buildDesktopWindowingCard());

        // 1. Section: 投影模式
        list.addView(buildSectionLabel("投影模式"), sectionLabelLp(14, 8));

        for (int i = 0; i < StateStore.MODES.length; i++) {
            String mode = StateStore.MODES[i];
            View card = buildModeCard(mode);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.bottomMargin = dp(8);
            list.addView(card, lp);
        }

        // 2. Section: 主显示器 (Item 1 — enabled in extend mode)
        list.addView(buildSectionLabel("主显示器"), sectionLabelLp(8, 8));
        list.addView(buildPrimaryDisplaySection());

        // 3. Section: 外接显示器亮度 (Item 3 — 10%–100% smooth slider + DDC/CI vs HWC badge)
        list.addView(buildSectionLabel("外接显示器亮度"), sectionLabelLp(14, 8));
        list.addView(buildBrightnessCard());

        // 4. Section: 目标输出规格 (Dynamic M3 Resolution & Refresh-Rate Selector)
        list.addView(buildSectionLabel("目标输出规格"), sectionLabelLp(14, 8));
        list.addView(buildOutputSpecCard());

        // Subtle M3 caption tip
        TextView shortcutTip = new TextView(this);
        shortcutTip.setText("快捷键：外接键盘按 Win + P 可随时呼出侧边快速投影与亮度面板");
        shortcutTip.setTextColor(mTheme.onSurfaceVariant);
        shortcutTip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        LinearLayout.LayoutParams tipLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tipLp.topMargin = dp(12);
        tipLp.bottomMargin = dp(6);
        tipLp.leftMargin = dp(4);
        list.addView(shortcutTip, tipLp);

        root.addView(sv, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        // M3 Pill Footer Actions
        LinearLayout footer = new LinearLayout(this);
        footer.setOrientation(LinearLayout.HORIZONTAL);
        footer.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams footerLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        footerLp.topMargin = dp(12);

        TextView winpBtn = new TextView(this);
        winpBtn.setText("快速投影");
        winpBtn.setTextColor(mTheme.primary);
        winpBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        winpBtn.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        winpBtn.setPadding(dp(12), dp(9), dp(12), dp(9));
        winpBtn.setBackground(M3Theme.rippleShape(
                Color.TRANSPARENT, mTheme.rippleColorOn(mTheme.primary), dp(999), 0, 0));
        winpBtn.setOnClickListener(v -> {
            Intent i = new Intent(this, WinPActivity.class);
            i.setAction(StateStore.ACTION_WIN_P);
            startActivity(i);
        });
        footer.addView(winpBtn);

        footer.addView(new View(this), new LinearLayout.LayoutParams(0, 1, 1f));

        TextView sysBtn = new TextView(this);
        sysBtn.setText("系统显示设置");
        sysBtn.setTextColor(mTheme.onSecondaryContainer);
        sysBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        sysBtn.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        sysBtn.setPadding(dp(16), dp(10), dp(16), dp(10));
        sysBtn.setBackground(M3Theme.rippleShape(
                mTheme.secondaryContainer, mTheme.rippleColorOn(mTheme.onSecondaryContainer),
                dp(999), 0, 0));
        sysBtn.setOnClickListener(v -> openSystemDisplaySettings());
        LinearLayout.LayoutParams sysLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        sysLp.rightMargin = dp(8);
        footer.addView(sysBtn, sysLp);

        TextView closeBtn = new TextView(this);
        closeBtn.setText("完成");
        closeBtn.setTextColor(mTheme.onPrimary);
        closeBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        closeBtn.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        closeBtn.setPadding(dp(20), dp(10), dp(20), dp(10));
        closeBtn.setBackground(M3Theme.rippleShape(
                mTheme.primary, mTheme.rippleColorOn(mTheme.onPrimary), dp(999), 0, 0));
        closeBtn.setOnClickListener(v -> finish());
        footer.addView(closeBtn);

        root.addView(footer, footerLp);
        return outer;
    }

    private View buildDesktopWindowingCard() {
        mDesktopCard = new LinearLayout(this);
        mDesktopCard.setOrientation(LinearLayout.HORIZONTAL);
        mDesktopCard.setGravity(Gravity.CENTER_VERTICAL);
        mDesktopCard.setPadding(dp(14), dp(14), dp(16), dp(14));

        mDesktopIconBadge = new FrameLayout(this);
        mDesktopIcon = new OsdIconView(this, OsdIconView.ICON_DESKTOP_WINDOW);
        mDesktopIconBadge.addView(mDesktopIcon, new FrameLayout.LayoutParams(
                dp(22), dp(22), Gravity.CENTER));
        LinearLayout.LayoutParams badgeLp = new LinearLayout.LayoutParams(dp(44), dp(44));
        badgeLp.rightMargin = dp(14);
        mDesktopCard.addView(mDesktopIconBadge, badgeLp);

        LinearLayout texts = new LinearLayout(this);
        texts.setOrientation(LinearLayout.VERTICAL);

        mDesktopTitle = new TextView(this);
        mDesktopTitle.setText("桌面窗口模式");
        mDesktopTitle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        mDesktopTitle.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        texts.addView(mDesktopTitle);

        mDesktopDesc = new TextView(this);
        mDesktopDesc.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        dlp.topMargin = dp(2);
        texts.addView(mDesktopDesc, dlp);

        mDesktopCard.addView(texts, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        // Material 3 Expressive 52dp x 32dp pill switch
        mDesktopSwitchTrack = new FrameLayout(this);
        mDesktopSwitchThumb = new View(this);
        mDesktopSwitchTrack.addView(mDesktopSwitchThumb, new FrameLayout.LayoutParams(
                dp(24), dp(24), Gravity.CENTER_VERTICAL | Gravity.START));
        LinearLayout.LayoutParams swLp = new LinearLayout.LayoutParams(dp(52), dp(32));
        swLp.leftMargin = dp(12);
        mDesktopCard.addView(mDesktopSwitchTrack, swLp);

        mDesktopCard.setOnClickListener(v -> onToggleDesktopWindowing());
        return mDesktopCard;
    }

    private void onToggleDesktopWindowing() {
        StateStore.DisplayState st = StateStore.readState(this);
        boolean current = (mOptimisticDesktop != null
                && SystemClock.uptimeMillis() < mOptimisticDesktopUntilMs)
                ? mOptimisticDesktop.booleanValue()
                : st.desktopWindowing;
        boolean nextEnabled = !current;

        mOptimisticDesktop = nextEnabled;
        mOptimisticDesktopUntilMs = SystemClock.uptimeMillis() + OPTIMISTIC_HOLD_MS;

        StateStore.writeDesktopWindowingFastAsync(this, nextEnabled, "ui");
        st.desktopWindowing = nextEnabled;
        st.desktopSource = nextEnabled
                ? StateStore.DESKTOP_SOURCE_MANUAL_ON
                : StateStore.DESKTOP_SOURCE_MANUAL_OFF;
        updateDesktopWindowingSection(st);

        try {
            TileService.requestListeningState(
                    this, new ComponentName(this, DesktopModeTileService.class));
        } catch (Exception ignored) {
        }

        Toast.makeText(
                this,
                nextEnabled ? "已开启桌面窗口模式" : "已关闭桌面窗口模式，恢复全屏",
                Toast.LENGTH_SHORT).show();
        mHandler.postDelayed(this::refreshUi, 450);
    }

    private void updateDesktopWindowingSection(StateStore.DisplayState st) {
        if (mDesktopCard == null) return;
        boolean enabled = (mOptimisticDesktop != null
                && SystemClock.uptimeMillis() < mOptimisticDesktopUntilMs)
                ? mOptimisticDesktop.booleanValue()
                : st.desktopWindowing;

        StateStore.DisplayState effective = st;
        if (enabled != st.desktopWindowing) {
            effective = new StateStore.DisplayState();
            effective.connected = st.connected;
            effective.desktopWindowing = enabled;
            effective.desktopSource = enabled
                    ? StateStore.DESKTOP_SOURCE_MANUAL_ON
                    : StateStore.DESKTOP_SOURCE_MANUAL_OFF;
        }

        int cardBg = enabled ? mTheme.primaryContainer : mTheme.surfaceContainer;
        int titleColor = enabled ? mTheme.onPrimaryContainer : mTheme.onSurface;
        int descColor = enabled
                ? M3Theme.withAlpha(mTheme.onPrimaryContainer, 210)
                : mTheme.onSurfaceVariant;
        int badgeBg = enabled ? mTheme.primary : mTheme.surfaceContainerHighest;
        int iconColor = enabled ? mTheme.onPrimary : mTheme.onSurfaceVariant;

        mDesktopCard.setBackground(M3Theme.rippleShape(
                cardBg, mTheme.rippleColorOn(titleColor), dp(20), 0, 0));
        mDesktopIconBadge.setBackground(M3Theme.shape(badgeBg, dp(16), 0, 0));
        mDesktopIcon.setColor(iconColor);
        mDesktopTitle.setTextColor(titleColor);
        mDesktopDesc.setTextColor(descColor);
        mDesktopDesc.setText(StateStore.desktopCardDesc(effective));

        if (enabled) {
            mDesktopSwitchTrack.setBackground(M3Theme.shape(mTheme.primary, dp(999), 0, 0));
            mDesktopSwitchThumb.setBackground(M3Theme.shape(mTheme.onPrimary, dp(999), 0, 0));
            FrameLayout.LayoutParams tlp = new FrameLayout.LayoutParams(
                    dp(24), dp(24), Gravity.CENTER_VERTICAL | Gravity.END);
            tlp.rightMargin = dp(4);
            mDesktopSwitchThumb.setLayoutParams(tlp);
        } else {
            mDesktopSwitchTrack.setBackground(M3Theme.shape(
                    mTheme.surfaceContainerHighest, dp(999), dp(1.5f), mTheme.outline));
            mDesktopSwitchThumb.setBackground(M3Theme.shape(mTheme.outline, dp(999), 0, 0));
            FrameLayout.LayoutParams tlp = new FrameLayout.LayoutParams(
                    dp(16), dp(16), Gravity.CENTER_VERTICAL | Gravity.START);
            tlp.leftMargin = dp(8);
            mDesktopSwitchThumb.setLayoutParams(tlp);
        }
    }

    private View buildPrimaryDisplaySection() {
        LinearLayout wrap = new LinearLayout(this);
        wrap.setOrientation(LinearLayout.VERTICAL);

        mPrimarySegTrack = new LinearLayout(this);
        mPrimarySegTrack.setOrientation(LinearLayout.HORIZONTAL);
        mPrimarySegTrack.setPadding(dp(4), dp(4), dp(4), dp(4));
        mPrimarySegTrack.setBackground(M3Theme.shape(mTheme.surfaceContainer, dp(999), 0, 0));

        // Left segment: 内置屏幕
        mPrimaryInternalBtn = new LinearLayout(this);
        mPrimaryInternalBtn.setOrientation(LinearLayout.HORIZONTAL);
        mPrimaryInternalBtn.setGravity(Gravity.CENTER);
        mPrimaryInternalBtn.setPadding(dp(12), dp(10), dp(12), dp(10));
        mPrimaryInternalIcon = new OsdIconView(this, OsdIconView.ICON_TABLET);
        LinearLayout.LayoutParams i1Lp = new LinearLayout.LayoutParams(dp(18), dp(18));
        i1Lp.rightMargin = dp(7);
        mPrimaryInternalBtn.addView(mPrimaryInternalIcon, i1Lp);
        mPrimaryInternalLabel = new TextView(this);
        mPrimaryInternalLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        mPrimaryInternalLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mPrimaryInternalBtn.addView(mPrimaryInternalLabel);
        mPrimaryInternalBtn.setOnClickListener(v -> onSelectPrimary(StateStore.PRIMARY_INTERNAL));

        // Right segment: 外接显示器
        mPrimaryExternalBtn = new LinearLayout(this);
        mPrimaryExternalBtn.setOrientation(LinearLayout.HORIZONTAL);
        mPrimaryExternalBtn.setGravity(Gravity.CENTER);
        mPrimaryExternalBtn.setPadding(dp(12), dp(10), dp(12), dp(10));
        mPrimaryExternalIcon = new OsdIconView(this, OsdIconView.ICON_MONITOR);
        LinearLayout.LayoutParams i2Lp = new LinearLayout.LayoutParams(dp(18), dp(18));
        i2Lp.rightMargin = dp(7);
        mPrimaryExternalBtn.addView(mPrimaryExternalIcon, i2Lp);
        mPrimaryExternalLabel = new TextView(this);
        mPrimaryExternalLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        mPrimaryExternalLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mPrimaryExternalBtn.addView(mPrimaryExternalLabel);
        mPrimaryExternalBtn.setOnClickListener(v -> onSelectPrimary(StateStore.PRIMARY_EXTERNAL));

        LinearLayout.LayoutParams lp1 = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        lp1.rightMargin = dp(4);
        LinearLayout.LayoutParams lp2 = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        mPrimarySegTrack.addView(mPrimaryInternalBtn, lp1);
        mPrimarySegTrack.addView(mPrimaryExternalBtn, lp2);
        wrap.addView(mPrimarySegTrack);

        mPrimaryHint = new TextView(this);
        mPrimaryHint.setTextColor(mTheme.onSurfaceVariant);
        mPrimaryHint.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        LinearLayout.LayoutParams hlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hlp.topMargin = dp(6);
        hlp.leftMargin = dp(4);
        hlp.rightMargin = dp(4);
        wrap.addView(mPrimaryHint, hlp);

        return wrap;
    }

    private View buildBrightnessCard() {
        mBrightnessCard = new LinearLayout(this);
        mBrightnessCard.setOrientation(LinearLayout.VERTICAL);
        mBrightnessCard.setPadding(dp(16), dp(14), dp(16), dp(12));
        mBrightnessCard.setBackground(M3Theme.shape(mTheme.surfaceContainer, dp(20), 0, 0));

        // Top row: circular sun icon badge + monitor label + backend badge + percentage readout
        LinearLayout topRow = new LinearLayout(this);
        topRow.setOrientation(LinearLayout.HORIZONTAL);
        topRow.setGravity(Gravity.CENTER_VERTICAL);

        mBrightnessIconBadge = new FrameLayout(this);
        mBrightnessIcon = new OsdIconView(this, OsdIconView.ICON_BRIGHTNESS);
        mBrightnessIconBadge.addView(mBrightnessIcon, new FrameLayout.LayoutParams(
                dp(20), dp(20), Gravity.CENTER));
        LinearLayout.LayoutParams badgeLp = new LinearLayout.LayoutParams(dp(38), dp(38));
        badgeLp.rightMargin = dp(12);
        topRow.addView(mBrightnessIconBadge, badgeLp);

        LinearLayout titleWrap = new LinearLayout(this);
        titleWrap.setOrientation(LinearLayout.HORIZONTAL);
        titleWrap.setGravity(Gravity.CENTER_VERTICAL);

        mBrightnessMonitorTitle = new TextView(this);
        mBrightnessMonitorTitle.setTextColor(mTheme.onSurface);
        mBrightnessMonitorTitle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f);
        mBrightnessMonitorTitle.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        titleWrap.addView(mBrightnessMonitorTitle);

        mBrightnessBackendBadge = new TextView(this);
        mBrightnessBackendBadge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f);
        mBrightnessBackendBadge.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mBrightnessBackendBadge.setPadding(dp(9), dp(3), dp(9), dp(3));
        LinearLayout.LayoutParams bbLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        bbLp.leftMargin = dp(8);
        titleWrap.addView(mBrightnessBackendBadge, bbLp);

        topRow.addView(titleWrap, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        mBrightnessValueText = new TextView(this);
        mBrightnessValueText.setTextColor(mTheme.onSurface);
        mBrightnessValueText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 17f);
        mBrightnessValueText.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mBrightnessValueText.setFontFeatureSettings("tnum");
        mBrightnessValueText.setGravity(Gravity.END);
        LinearLayout.LayoutParams valLp = new LinearLayout.LayoutParams(
                dp(52), ViewGroup.LayoutParams.WRAP_CONTENT);
        valLp.leftMargin = dp(8);
        topRow.addView(mBrightnessValueText, valLp);

        mBrightnessCard.addView(topRow);

        // Middle row: Android 16 MD3 Expressive Slider (10%–100%)
        mBrightnessSlider = new M3SliderView(this);
        mBrightnessSlider.applyTheme(mTheme);
        mBrightnessSlider.setRange(StateStore.EXT_BRIGHTNESS_MIN, StateStore.EXT_BRIGHTNESS_MAX);
        mBrightnessSlider.setStepSize(5);
        mBrightnessSlider.setOnValueChangeListener(new M3SliderView.OnValueChangeListener() {
            @Override
            public void onStartTrackingTouch(int value) {
                mDraggingBrightness = true;
                mBrightnessThrottle.reset();
            }

            @Override
            public void onValueChanged(int value, boolean fromUser) {
                if (!fromUser) return;
                mLocalBrightness = value;
                mLastUserBrightnessMs = SystemClock.uptimeMillis();
                mBrightnessValueText.setText(value + "%");
                mBrightnessIcon.setLevel((value - StateStore.EXT_BRIGHTNESS_MIN) / 90f);
                mBrightnessThrottle.stream(StateStore.OSD_TARGET_EXTERNAL, value, false);
            }

            @Override
            public void onStopTrackingTouch(int value) {
                mDraggingBrightness = false;
                mLocalBrightness = value;
                mLastUserBrightnessMs = SystemClock.uptimeMillis();
                mBrightnessValueText.setText(value + "%");
                mBrightnessIcon.setLevel((value - StateStore.EXT_BRIGHTNESS_MIN) / 90f);
                mBrightnessThrottle.stream(StateStore.OSD_TARGET_EXTERNAL, value, true);
            }
        });
        LinearLayout.LayoutParams sliderLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(38));
        sliderLp.topMargin = dp(10);
        mBrightnessCard.addView(mBrightnessSlider, sliderLp);

        // Bottom caption hint
        mBrightnessHint = new TextView(this);
        mBrightnessHint.setTextColor(mTheme.onSurfaceVariant);
        mBrightnessHint.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        LinearLayout.LayoutParams hintLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hintLp.topMargin = dp(4);
        mBrightnessCard.addView(mBrightnessHint, hintLp);

        return mBrightnessCard;
    }

    private View buildOutputSpecCard() {
        mOutputSpecCard = new LinearLayout(this);
        mOutputSpecCard.setOrientation(LinearLayout.VERTICAL);
        mOutputSpecCard.setPadding(dp(16), dp(14), dp(16), dp(14));
        mOutputSpecCard.setBackground(M3Theme.shape(mTheme.surfaceContainer, dp(20), 0, 0));

        // Top row: live output readout + M3 "自动最佳" pill
        LinearLayout topRow = new LinearLayout(this);
        topRow.setOrientation(LinearLayout.HORIZONTAL);
        topRow.setGravity(Gravity.CENTER_VERTICAL);

        LinearLayout titleWrap = new LinearLayout(this);
        titleWrap.setOrientation(LinearLayout.VERTICAL);

        mOutputSpecTitle = new TextView(this);
        mOutputSpecTitle.setTextColor(mTheme.onSurface);
        mOutputSpecTitle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14.5f);
        mOutputSpecTitle.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mOutputSpecTitle.setFontFeatureSettings("tnum");
        titleWrap.addView(mOutputSpecTitle);

        mOutputSpecSubtitle = new TextView(this);
        mOutputSpecSubtitle.setTextColor(mTheme.onSurfaceVariant);
        mOutputSpecSubtitle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        mOutputSpecSubtitle.setFontFeatureSettings("tnum");
        LinearLayout.LayoutParams subLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        subLp.topMargin = dp(2);
        titleWrap.addView(mOutputSpecSubtitle, subLp);

        topRow.addView(titleWrap, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        mAutoBestPill = buildDynamicChip("自动最佳", () -> onSelectTargetMode(StateStore.TARGET_MODE_AUTO));
        LinearLayout.LayoutParams autoLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        autoLp.leftMargin = dp(10);
        topRow.addView(mAutoBestPill, autoLp);

        mOutputSpecCard.addView(topRow);

        // Hairline divider
        View divider = new View(this);
        divider.setBackgroundColor(mTheme.outlineVariant);
        LinearLayout.LayoutParams divLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
        divLp.topMargin = dp(12);
        divLp.bottomMargin = dp(10);
        mOutputSpecCard.addView(divider, divLp);

        // Connected dynamic selector rows (Resolution pills + Refresh-Rate pills)
        mOutputSelectorsWrap = new LinearLayout(this);
        mOutputSelectorsWrap.setOrientation(LinearLayout.VERTICAL);

        TextView resLabel = new TextView(this);
        resLabel.setText("分辨率");
        resLabel.setTextColor(mTheme.onSurfaceVariant);
        resLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        resLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams rlLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlLp.bottomMargin = dp(6);
        mOutputSelectorsWrap.addView(resLabel, rlLp);

        HorizontalScrollView resScroll = new HorizontalScrollView(this);
        resScroll.setHorizontalScrollBarEnabled(false);
        resScroll.setHorizontalFadingEdgeEnabled(true);
        resScroll.setFadingEdgeLength(dp(20));
        resScroll.setOverScrollMode(View.OVER_SCROLL_NEVER);
        mResPillRow = new LinearLayout(this);
        mResPillRow.setOrientation(LinearLayout.HORIZONTAL);
        resScroll.addView(mResPillRow, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        mOutputSelectorsWrap.addView(resScroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        TextView hzLabel = new TextView(this);
        hzLabel.setText("刷新率");
        hzLabel.setTextColor(mTheme.onSurfaceVariant);
        hzLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        hzLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams hlLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hlLp.topMargin = dp(10);
        hlLp.bottomMargin = dp(6);
        mOutputSelectorsWrap.addView(hzLabel, hlLp);

        HorizontalScrollView hzScroll = new HorizontalScrollView(this);
        hzScroll.setHorizontalScrollBarEnabled(false);
        hzScroll.setHorizontalFadingEdgeEnabled(true);
        hzScroll.setFadingEdgeLength(dp(20));
        hzScroll.setOverScrollMode(View.OVER_SCROLL_NEVER);
        mHzPillRow = new LinearLayout(this);
        mHzPillRow.setOrientation(LinearLayout.HORIZONTAL);
        hzScroll.addView(mHzPillRow, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        mOutputSelectorsWrap.addView(hzScroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        mOutputSpecCard.addView(mOutputSelectorsWrap);

        // Disconnected / disabled / loading clean hint state
        mOutputHint = new TextView(this);
        mOutputHint.setTextColor(mTheme.onSurfaceVariant);
        mOutputHint.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        mOutputSpecCard.addView(mOutputHint, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        return mOutputSpecCard;
    }

    private TextView buildDynamicChip(String text, Runnable onClick) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        tv.setFontFeatureSettings("tnum");
        tv.setGravity(Gravity.CENTER);
        tv.setSingleLine(true);
        tv.setPadding(dp(14), dp(8), dp(14), dp(8));
        tv.setOnClickListener(v -> onClick.run());
        return tv;
    }

    private TextView buildSectionLabel(String text) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextColor(mTheme.primary);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        return tv;
    }

    private LinearLayout.LayoutParams sectionLabelLp(int topDp, int bottomDp) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(topDp);
        lp.bottomMargin = dp(bottomDp);
        lp.leftMargin = dp(4);
        return lp;
    }

    private View buildModeCard(final String mode) {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.HORIZONTAL);
        card.setGravity(Gravity.CENTER_VERTICAL);
        card.setPadding(dp(14), dp(12), dp(16), dp(12));

        // M3 tonal icon badge
        FrameLayout iconBadge = new FrameLayout(this);
        ModeIconView icon = new ModeIconView(this, mode);
        FrameLayout.LayoutParams ivLp = new FrameLayout.LayoutParams(
                dp(30), dp(22), Gravity.CENTER);
        iconBadge.addView(icon, ivLp);
        LinearLayout.LayoutParams badgeLp = new LinearLayout.LayoutParams(dp(44), dp(44));
        badgeLp.rightMargin = dp(14);
        card.addView(iconBadge, badgeLp);

        LinearLayout texts = new LinearLayout(this);
        texts.setOrientation(LinearLayout.VERTICAL);

        TextView name = new TextView(this);
        name.setText(StateStore.modeLabel(mode));
        name.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        name.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        texts.addView(name);

        TextView desc = new TextView(this);
        desc.setText(StateStore.modeDesc(mode));
        desc.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        dlp.topMargin = dp(2);
        texts.addView(desc, dlp);

        card.addView(texts, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        TextView check = new TextView(this);
        check.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        check.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        check.setPadding(dp(10), dp(4), dp(10), dp(4));
        LinearLayout.LayoutParams checkLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        checkLp.leftMargin = dp(10);
        card.addView(check, checkLp);

        card.setOnClickListener(v -> onSelectMode(mode));
        mModeCards.put(mode, card);
        mModeIconBadges.put(mode, iconBadge);
        mModeIcons.put(mode, icon);
        mModeTitles.put(mode, name);
        mModeDescs.put(mode, desc);
        mModeChecks.put(mode, check);
        return card;
    }

    private void onSelectMode(String mode) {
        StateStore.DisplayState st = StateStore.readState(this);
        if (StateStore.MODE_EXTERNAL_ONLY.equals(mode) && !st.connected) {
            Toast.makeText(this, "未检测到外接显示器，无法启用“仅外接”模式", Toast.LENGTH_SHORT).show();
            return;
        }
        StateStore.writeCommand(this, mode, null, null);
        st.mode = mode;
        applySelectionHighlight(st);
        String msg = "已切换为：" + StateStore.modeLabel(mode);
        if (StateStore.MODE_EXTERNAL_ONLY.equals(mode)) {
            msg += "（拔掉线缆或按 Win+P 可恢复平板屏幕）";
        }
        Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
        mHandler.postDelayed(this::refreshUi, 900);
    }

    private void onSelectPrimary(String primary) {
        StateStore.DisplayState st = StateStore.readState(this);
        if (!st.connected || !StateStore.MODE_EXTEND.equals(st.mode)) {
            Toast.makeText(this, "仅在连接外接显示器并处于「拓展」模式时可切换主显示器", Toast.LENGTH_SHORT).show();
            return;
        }
        mOptimisticPrimary = primary;
        mOptimisticPrimaryUntilMs = SystemClock.uptimeMillis() + OPTIMISTIC_HOLD_MS;
        StateStore.writePrimaryCommand(this, primary);
        st.primary = primary;
        updatePrimarySection(st);
        String targetName = StateStore.PRIMARY_EXTERNAL.equals(primary)
                ? StateStore.monitorDisplayName(st)
                : "内置屏幕";
        Toast.makeText(this, "主显示器已切换为：" + targetName, Toast.LENGTH_SHORT).show();
        mHandler.postDelayed(this::refreshUi, 750);
    }

    private void onSelectResolution(String resKey) {
        StateStore.DisplayState st = StateStore.readState(this);
        Map<String, List<Integer>> grouped = StateStore.groupModesByResolution(st.supportedModes);
        List<Integer> rates = grouped.get(resKey);
        if (rates == null || rates.isEmpty()) return;

        int preferredHz = parseIntSafe(StateStore.monitorHz(st), -1);
        StateStore.OutputMode curTarget = StateStore.parseOutputMode(effectiveTargetMode(st));
        if (curTarget != null) {
            preferredHz = curTarget.hz;
        }
        int pickHz = rates.contains(preferredHz) ? preferredHz : rates.get(0);
        mSelectedResForHz = resKey;
        onSelectTargetMode(resKey + "@" + pickHz);
    }

    private void onSelectRefreshRate(int hz) {
        StateStore.DisplayState st = StateStore.readState(this);
        Map<String, List<Integer>> grouped = StateStore.groupModesByResolution(st.supportedModes);
        if (grouped.isEmpty()) return;

        String resKey = mSelectedResForHz;
        if (resKey == null || !grouped.containsKey(resKey)) {
            String liveRes = normalizeResKey(st.res);
            resKey = grouped.containsKey(liveRes) ? liveRes : grouped.keySet().iterator().next();
        }
        List<Integer> rates = grouped.get(resKey);
        if (rates == null || !rates.contains(hz)) return;
        onSelectTargetMode(resKey + "@" + hz);
    }

    private void onSelectTargetMode(String targetMode) {
        String norm = StateStore.normalizeTargetMode(targetMode);
        if (norm == null) return;

        mOptimisticTargetMode = norm;
        mOptimisticTargetModeUntilMs = SystemClock.uptimeMillis() + TARGET_MODE_OPTIMISTIC_HOLD_MS;

        StateStore.writeTargetModeCommand(this, norm);
        StateStore.DisplayState st = StateStore.readState(this);
        st.targetMode = norm;
        StateStore.OutputMode parsed = StateStore.parseOutputMode(norm);
        if (parsed != null && st.connected && !StateStore.MODE_DISABLED.equals(st.mode)) {
            st.res = parsed.resKey();
            st.hz = String.valueOf(parsed.hz);
        }
        updateOutputSpecSection(st);

        String toastMsg = StateStore.TARGET_MODE_AUTO.equals(norm)
                ? "目标输出已设为：自动最佳"
                : ("目标输出已设为：" + StateStore.formatTargetModeLabel(norm));
        Toast.makeText(this, toastMsg, Toast.LENGTH_SHORT).show();
        mHandler.postDelayed(this::refreshUi, 950);
    }

    private String effectiveTargetMode(StateStore.DisplayState st) {
        if (mOptimisticTargetMode != null && SystemClock.uptimeMillis() < mOptimisticTargetModeUntilMs) {
            return mOptimisticTargetMode;
        }
        String norm = (st != null) ? StateStore.normalizeTargetMode(st.targetMode) : null;
        return (norm != null) ? norm : StateStore.TARGET_MODE_AUTO;
    }

    private static String normalizeResKey(String res) {
        if (res == null) return "";
        return res.trim().replace('×', 'x').replace('X', 'x');
    }

    private static int parseIntSafe(String raw, int fallback) {
        if (raw == null || raw.isEmpty()) return fallback;
        try {
            return Integer.parseInt(raw.trim());
        } catch (Exception ignored) {
            return fallback;
        }
    }

    private void refreshUi() {
        StateStore.DisplayState st = StateStore.readState(this);
        if (!st.connected) {
            StateReceiver.cancelNotification(this);
        }
        if (mOptimisticPrimary != null && SystemClock.uptimeMillis() < mOptimisticPrimaryUntilMs) {
            st.primary = mOptimisticPrimary;
        }

        if (st.connected) {
            if (StateStore.MODE_DISABLED.equals(st.mode)) {
                mStatusBadge.setBackground(M3Theme.shape(mTheme.tertiaryContainer, dp(999), 0, 0));
                mStatusBadge.setTextColor(mTheme.onTertiaryContainer);
                mStatusBadge.setText("● 已停用");
            } else {
                mStatusBadge.setBackground(M3Theme.shape(mTheme.primaryContainer, dp(999), 0, 0));
                mStatusBadge.setTextColor(mTheme.onPrimaryContainer);
                mStatusBadge.setText("● 已连接");
            }
            String nm = StateStore.monitorDisplayName(st);
            String spec = StateStore.formatActiveResHz(st);
            if (StateStore.MODE_DISABLED.equals(st.mode)) {
                mStatusDetail.setText(nm + " · 视频输出已关闭（拓展坞外设正常）");
            } else {
                String detail = (spec.isEmpty() ? nm : (nm + " · " + spec))
                        + " · 当前：" + StateStore.modeLabel(st.mode);
                if (StateStore.isExternalPrimaryEffective(st)) {
                    detail += " · 主屏：外接";
                }
                mStatusDetail.setText(detail);
            }
        } else {
            mStatusBadge.setBackground(M3Theme.shape(mTheme.surfaceContainerHighest, dp(999), 0, 0));
            mStatusBadge.setTextColor(mTheme.onSurfaceVariant);
            mStatusBadge.setText("未连接");
            mStatusDetail.setText("未检测到 HDMI / DP 外接显示器（可预设插入后的默认模式）");
        }

        mRestoreBanner.setVisibility(st.internalOff ? View.VISIBLE : View.GONE);
        applySelectionHighlight(st);
    }

    private void applySelectionHighlight(StateStore.DisplayState st) {
        for (Map.Entry<String, View> e : mModeCards.entrySet()) {
            String key = e.getKey();
            boolean selected = key.equals(st.mode);
            boolean unavailable = StateStore.MODE_EXTERNAL_ONLY.equals(key) && !st.connected;

            int cardBg = selected ? mTheme.primaryContainer : mTheme.surfaceContainer;
            int contentColor = selected ? mTheme.onPrimaryContainer : mTheme.onSurface;
            int subColor = selected
                    ? M3Theme.withAlpha(mTheme.onPrimaryContainer, 210)
                    : mTheme.onSurfaceVariant;

            e.getValue().setBackground(M3Theme.rippleShape(
                    cardBg, mTheme.rippleColorOn(contentColor), dp(20), 0, 0));
            e.getValue().setAlpha(unavailable ? 0.50f : 1.0f);

            FrameLayout badge = mModeIconBadges.get(key);
            int iconBadgeBg = selected ? mTheme.primary : mTheme.surfaceContainerHighest;
            if (badge != null) {
                badge.setBackground(M3Theme.shape(iconBadgeBg, dp(16), 0, 0));
            }

            ModeIconView icon = mModeIcons.get(key);
            if (icon != null) {
                int iconActive = selected ? mTheme.onPrimary : mTheme.onSurface;
                int iconMuted = selected
                        ? M3Theme.withAlpha(mTheme.onPrimary, 120)
                        : M3Theme.withAlpha(mTheme.onSurfaceVariant, 130);
                int iconFill = M3Theme.withAlpha(iconActive, selected ? 52 : 34);
                icon.setColors(iconActive, iconMuted, iconFill, iconBadgeBg);
            }

            TextView title = mModeTitles.get(key);
            if (title != null) title.setTextColor(contentColor);

            TextView desc = mModeDescs.get(key);
            if (desc != null) desc.setTextColor(subColor);

            TextView check = mModeChecks.get(key);
            if (check != null) {
                if (selected) {
                    check.setVisibility(View.VISIBLE);
                    check.setText("✓ 当前");
                    check.setTextColor(mTheme.onPrimary);
                    check.setBackground(M3Theme.shape(mTheme.primary, dp(999), 0, 0));
                } else {
                    check.setVisibility(View.GONE);
                }
            }
        }

        updateDesktopWindowingSection(st);
        updatePrimarySection(st);
        updateBrightnessSection(st);
        updateOutputSpecSection(st);
    }

    private void updatePrimarySection(StateStore.DisplayState st) {
        boolean canSwitchPrimary = st.connected && StateStore.MODE_EXTEND.equals(st.mode);
        boolean isExternal = StateStore.PRIMARY_EXTERNAL.equals(st.primary);

        mPrimarySegTrack.setAlpha(canSwitchPrimary ? 1.0f : 0.48f);

        String extLabel = st.connected
                ? ("外接显示器 (" + StateStore.monitorDisplayName(st) + ")")
                : "外接显示器";
        if (extLabel.length() > 16) {
            extLabel = "外接显示器";
        }
        stylePrimarySegment(mPrimaryInternalBtn, mPrimaryInternalIcon, mPrimaryInternalLabel,
                !isExternal, "内置屏幕");
        stylePrimarySegment(mPrimaryExternalBtn, mPrimaryExternalIcon, mPrimaryExternalLabel,
                isExternal, extLabel);

        if (!st.connected) {
            mPrimaryHint.setText("连接外接显示器并处于「拓展」模式后可切换主显示器");
        } else if (StateStore.MODE_EXTEND.equals(st.mode)) {
            if (isExternal) {
                mPrimaryHint.setText("当前外接显示器为主屏：新启动应用、通知栏与鼠标主屏优先显示在外接屏（拔线自动恢复）");
            } else {
                mPrimaryHint.setText("当前平板内置屏幕为主屏；可切换外接显示器为主屏以获得桌面主屏体验");
            }
        } else if (StateStore.MODE_MIRROR.equals(st.mode)) {
            mPrimaryHint.setText("当前为「镜像」模式，切换至「拓展」模式后可设置主显示器");
        } else if (StateStore.MODE_EXTERNAL_ONLY.equals(st.mode)) {
            mPrimaryHint.setText("当前为「仅外接」模式，外接显示器已作为唯一活动屏幕");
        } else {
            mPrimaryHint.setText("外接视频输出已关闭，切换至「拓展」模式后可设置主显示器");
        }
    }

    private void stylePrimarySegment(
            LinearLayout btn, OsdIconView icon, TextView label, boolean selected, String text) {
        int bg = selected ? mTheme.primaryContainer : Color.TRANSPARENT;
        int fg = selected ? mTheme.onPrimaryContainer : mTheme.onSurfaceVariant;
        btn.setBackground(M3Theme.rippleShape(bg, mTheme.rippleColorOn(fg), dp(999), 0, 0));
        icon.setColor(fg);
        label.setTextColor(fg);
        label.setText(selected ? ("✓ " + text) : text);
    }

    private void updateBrightnessSection(StateStore.DisplayState st) {
        boolean active = st.connected && !StateStore.MODE_DISABLED.equals(st.mode);
        mBrightnessCard.setAlpha(active ? 1.0f : 0.50f);
        mBrightnessSlider.setEnabled(active);

        int iconBg = active ? mTheme.primaryContainer : mTheme.surfaceContainerHighest;
        int iconFg = active ? mTheme.onPrimaryContainer : mTheme.onSurfaceVariant;
        mBrightnessIconBadge.setBackground(M3Theme.shape(iconBg, dp(999), 0, 0));
        mBrightnessIcon.setColor(iconFg);

        mBrightnessMonitorTitle.setText(st.connected ? StateStore.monitorDisplayName(st) : "外接显示器");

        boolean isDdc = StateStore.BACKEND_DDC.equals(st.extBrightnessBackend);
        mBrightnessBackendBadge.setText(StateStore.backendBadgeLabel(st.extBrightnessBackend));
        int chipBg = isDdc ? mTheme.tertiaryContainer : mTheme.secondaryContainer;
        int chipFg = isDdc ? mTheme.onTertiaryContainer : mTheme.onSecondaryContainer;
        mBrightnessBackendBadge.setBackground(M3Theme.shape(chipBg, dp(999), 0, 0));
        mBrightnessBackendBadge.setTextColor(chipFg);

        long now = SystemClock.uptimeMillis();
        int displayVal = (mDraggingBrightness || (now - mLastUserBrightnessMs) < OPTIMISTIC_HOLD_MS)
                ? mLocalBrightness
                : st.extBrightness;
        if (!mDraggingBrightness) {
            mBrightnessSlider.setValue(displayVal, false);
        }
        mBrightnessValueText.setText(displayVal + "%");
        mBrightnessIcon.setLevel((displayVal - StateStore.EXT_BRIGHTNESS_MIN) / 90f);

        if (!active) {
            mBrightnessHint.setText("连接外接显示器并启用视频输出后可调节亮度");
        } else if (isDdc) {
            mBrightnessHint.setText("DDC/CI 硬件背光控制（10%–100%）· 支持外接键盘亮度键实时调节");
        } else {
            mBrightnessHint.setText("硬件合成调光层（10%–100%，防纯黑锁死）· 支持外接键盘亮度键实时调节");
        }
    }

    private void updateOutputSpecSection(StateStore.DisplayState st) {
        if (mOutputSpecCard == null) return;

        String targetMode = effectiveTargetMode(st);
        boolean isAuto = StateStore.TARGET_MODE_AUTO.equals(targetMode);
        StateStore.OutputMode parsedTarget = isAuto ? null : StateStore.parseOutputMode(targetMode);
        boolean activeOutput = st.connected && !StateStore.MODE_DISABLED.equals(st.mode);
        Map<String, List<Integer>> grouped = StateStore.groupModesByResolution(st.supportedModes);
        boolean hasModes = activeOutput && !grouped.isEmpty();

        styleChip(mAutoBestPill, isAuto, false, "自动最佳");

        if (!st.connected) {
            mOutputSpecTitle.setText("未连接外接显示器");
            mOutputSpecSubtitle.setText("已保存偏好：" + StateStore.formatTargetModeLabel(targetMode));
        } else if (StateStore.MODE_DISABLED.equals(st.mode)) {
            mOutputSpecTitle.setText("视频输出已关闭");
            mOutputSpecSubtitle.setText("已保存偏好：" + StateStore.formatTargetModeLabel(targetMode));
        } else {
            String liveRes = StateStore.formatRes(st.res);
            String liveHz = StateStore.monitorHz(st);
            String liveSpec;
            if (!liveRes.isEmpty() && !liveHz.isEmpty()) {
                liveSpec = liveRes + " · " + liveHz + "Hz";
            } else if (!liveRes.isEmpty()) {
                liveSpec = liveRes;
            } else if (!liveHz.isEmpty()) {
                liveSpec = liveHz + "Hz";
            } else {
                liveSpec = "";
            }
            mOutputSpecTitle.setText(liveSpec.isEmpty() ? "正在同步显示规格…" : ("当前输出 · " + liveSpec));
            if (isAuto) {
                mOutputSpecSubtitle.setText("自动最佳 · 按当前外接显示器自动匹配");
            } else if (parsedTarget != null) {
                List<Integer> targetRates = grouped.get(parsedTarget.resKey());
                boolean supported = grouped.isEmpty()
                        || (targetRates != null && targetRates.contains(parsedTarget.hz));
                if (supported) {
                    mOutputSpecSubtitle.setText("已指定目标：" + parsedTarget.displayFullLabel());
                } else {
                    mOutputSpecSubtitle.setText(
                            "预设 " + parsedTarget.displayFullLabel() + " 当前屏不支持，已自动回退");
                }
            } else {
                mOutputSpecSubtitle.setText("自动最佳 · 按当前外接显示器自动匹配");
            }
        }

        if (!hasModes) {
            mOutputSpecCard.setAlpha(st.connected ? 0.62f : 0.80f);
            mOutputSelectorsWrap.setVisibility(View.GONE);
            mOutputHint.setVisibility(View.VISIBLE);
            if (!st.connected) {
                mOutputHint.setText("连接外接显示器后自动加载可用规格");
            } else if (StateStore.MODE_DISABLED.equals(st.mode)) {
                mOutputHint.setText("切换至镜像、拓展或仅外接模式后可选择分辨率与刷新率");
            } else {
                mOutputHint.setText("正在读取显示器支持的分辨率与刷新率…");
            }
            return;
        }

        mOutputSpecCard.setAlpha(1.0f);
        mOutputSelectorsWrap.setVisibility(View.VISIBLE);
        mOutputHint.setVisibility(View.GONE);

        String liveResKey = normalizeResKey(st.res);
        int liveHz = parseIntSafe(StateStore.monitorHz(st), -1);

        String chosenRes;
        int chosenHz = -1;
        if (!isAuto && parsedTarget != null && grouped.containsKey(parsedTarget.resKey())) {
            chosenRes = parsedTarget.resKey();
            List<Integer> rates = grouped.get(chosenRes);
            if (rates != null && rates.contains(parsedTarget.hz)) {
                chosenHz = parsedTarget.hz;
            } else if (rates != null && !rates.isEmpty()) {
                chosenHz = rates.get(0);
            }
        } else if (grouped.containsKey(liveResKey)) {
            chosenRes = liveResKey;
            List<Integer> rates = grouped.get(chosenRes);
            if (rates != null && rates.contains(liveHz)) {
                chosenHz = liveHz;
            } else if (rates != null && !rates.isEmpty()) {
                chosenHz = rates.get(0);
            }
        } else {
            chosenRes = grouped.keySet().iterator().next();
            List<Integer> rates = grouped.get(chosenRes);
            if (rates != null && !rates.isEmpty()) {
                chosenHz = rates.get(0);
            }
        }
        mSelectedResForHz = chosenRes;

        // Rebuild resolution pills only when available resolution set changes (preserves scroll)
        StringBuilder resKeyBuilder = new StringBuilder();
        for (String rKey : grouped.keySet()) {
            if (resKeyBuilder.length() > 0) resKeyBuilder.append(',');
            resKeyBuilder.append(rKey);
        }
        String resListKey = resKeyBuilder.toString();
        if (!resListKey.equals(mLastResListKey)) {
            mLastResListKey = resListKey;
            mResPillRow.removeAllViews();
            mResPills.clear();
            int idx = 0;
            int total = grouped.size();
            for (final String rKey : grouped.keySet()) {
                TextView pill = buildDynamicChip(
                        StateStore.formatRes(rKey),
                        () -> onSelectResolution(rKey));
                LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                if (idx < total - 1) {
                    lp.rightMargin = dp(8);
                }
                mResPillRow.addView(pill, lp);
                mResPills.put(rKey, pill);
                idx++;
            }
        }

        for (Map.Entry<String, TextView> entry : mResPills.entrySet()) {
            String rKey = entry.getKey();
            boolean activeRes = rKey.equals(chosenRes);
            styleChip(
                    entry.getValue(),
                    !isAuto && activeRes,
                    isAuto && activeRes,
                    StateStore.formatRes(rKey));
        }

        // Rebuild refresh-rate pills only when chosen resolution or its rates change
        List<Integer> rates = grouped.get(chosenRes);
        StringBuilder hzKeyBuilder = new StringBuilder(chosenRes).append(':');
        if (rates != null) {
            for (int i = 0; i < rates.size(); i++) {
                if (i > 0) hzKeyBuilder.append(',');
                hzKeyBuilder.append(rates.get(i));
            }
        }
        String hzListKey = hzKeyBuilder.toString();
        if (!hzListKey.equals(mLastHzListKey)) {
            mLastHzListKey = hzListKey;
            mHzPillRow.removeAllViews();
            mHzPills.clear();
            if (rates != null) {
                for (int i = 0; i < rates.size(); i++) {
                    final int rate = rates.get(i);
                    TextView pill = buildDynamicChip(rate + "Hz", () -> onSelectRefreshRate(rate));
                    LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                    if (i < rates.size() - 1) {
                        lp.rightMargin = dp(8);
                    }
                    mHzPillRow.addView(pill, lp);
                    mHzPills.put(rate, pill);
                }
            }
        }

        for (Map.Entry<Integer, TextView> entry : mHzPills.entrySet()) {
            int rate = entry.getKey().intValue();
            boolean activeRate = (rate == chosenHz);
            styleChip(
                    entry.getValue(),
                    !isAuto && activeRate,
                    isAuto && activeRate,
                    rate + "Hz");
        }
    }

    private void styleChip(TextView tv, boolean primarySelected, boolean autoActive, String baseLabel) {
        if (primarySelected) {
            tv.setText("✓ " + baseLabel);
            tv.setBackground(M3Theme.rippleShape(
                    mTheme.primaryContainer, mTheme.rippleColorOn(mTheme.onPrimaryContainer),
                    dp(999), 0, 0));
            tv.setTextColor(mTheme.onPrimaryContainer);
        } else if (autoActive) {
            tv.setText(baseLabel);
            tv.setBackground(M3Theme.rippleShape(
                    mTheme.secondaryContainer, mTheme.rippleColorOn(mTheme.onSecondaryContainer),
                    dp(999), dp(1.2f), M3Theme.withAlpha(mTheme.primary, 170)));
            tv.setTextColor(mTheme.onSecondaryContainer);
        } else {
            tv.setText(baseLabel);
            tv.setBackground(M3Theme.rippleShape(
                    mTheme.surfaceContainerHighest, mTheme.rippleColorOn(mTheme.onSurfaceVariant),
                    dp(999), 0, 0));
            tv.setTextColor(mTheme.onSurfaceVariant);
        }
    }

    private void openSystemDisplaySettings() {
        try {
            Intent i = new Intent(Settings.ACTION_DISPLAY_SETTINGS);
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            startActivity(i);
            finish();
        } catch (Exception e) {
            Toast.makeText(this, "无法打开系统显示设置", Toast.LENGTH_SHORT).show();
        }
    }

    private int dp(float v) {
        return M3Theme.dp(this, v);
    }
}
