package com.xiaomi.sheng.extdisplay;

import android.app.Activity;
import android.content.BroadcastReceiver;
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
import android.util.DisplayMetrics;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.animation.DecelerateInterpolator;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

public class WinPActivity extends Activity {
    private static final long AUTO_APPLY_DELAY_MS = 950L;
    private static final long OPTIMISTIC_HOLD_MS = 900L;

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private StateStore.BrightnessThrottle mBrightnessThrottle;
    private M3Theme mTheme;
    private StateStore.DisplayState mState = new StateStore.DisplayState();
    private int mSelectedIndex = 1;
    private boolean mAutoApplyArmed = false;

    private LinearLayout mPanel;
    private TextView mStatusBadge;
    private TextView mStatusDetail;
    private TextView mRestoreBanner;
    private TextView mHintText;

    private final View[] mRowViews = new View[StateStore.MODES.length];
    private final FrameLayout[] mIconBadges = new FrameLayout[StateStore.MODES.length];
    private final ModeIconView[] mRowIcons = new ModeIconView[StateStore.MODES.length];
    private final TextView[] mRowTitles = new TextView[StateStore.MODES.length];
    private final TextView[] mRowDescs = new TextView[StateStore.MODES.length];
    private final TextView[] mRowBadges = new TextView[StateStore.MODES.length];

    // Quick controls card: Primary display toggle (extend mode) + compact external brightness slider
    private LinearLayout mQuickControlCard;
    private LinearLayout mQuickPrimaryRow;
    private TextView mQuickPrimaryInternal;
    private TextView mQuickPrimaryExternal;
    private View mQuickDivider;
    private OsdIconView mQuickBrightnessIcon;
    private TextView mQuickBackendChip;
    private TextView mQuickBrightnessPct;
    private M3SliderView mQuickBrightnessSlider;

    private String mOptimisticPrimary = null;
    private long mOptimisticPrimaryUntilMs = 0L;
    private boolean mDraggingBrightness = false;
    private int mLocalBrightness = 100;
    private long mLastUserBrightnessMs = 0L;

    private final Runnable mAutoApplyRunnable = () -> {
        mAutoApplyArmed = false;
        commitSelection(true);
    };

    private final BroadcastReceiver mLocalReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            mState = StateStore.readState(WinPActivity.this);
            updateHeaderAndRows();
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        mBrightnessThrottle = new StateStore.BrightnessThrottle(this);
        configureWindow();
        mState = StateStore.readState(this);
        if (!mState.connected) {
            StateReceiver.cancelNotification(this);
        }
        mSelectedIndex = StateStore.modeIndex(mState.mode);
        mLocalBrightness = mState.extBrightness;

        rebuildUi(true);
        StateStore.writeCommand(this, null, null, "refresh_state");
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        configureWindow();
        rebuildUi(false);
    }

    private void rebuildUi(boolean animate) {
        mTheme = new M3Theme(this);
        setContentView(buildContentView());
        updateHeaderAndRows();
        if (animate) {
            animatePanelIn();
        }
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        // Subsequent Win+P press while switcher is open: cycle to next mode + arm settle timer
        mState = StateStore.readState(this);
        cycleSelection(+1, true);
    }

    @Override
    protected void onResume() {
        super.onResume();
        registerReceiver(
                mLocalReceiver,
                new IntentFilter(StateStore.ACTION_STATE_CHANGED),
                Context.RECEIVER_EXPORTED);
        mState = StateStore.readState(this);
        updateHeaderAndRows();
    }

    @Override
    protected void onPause() {
        super.onPause();
        mHandler.removeCallbacks(mAutoApplyRunnable);
        mAutoApplyArmed = false;
        if (mBrightnessThrottle != null) {
            mBrightnessThrottle.reset();
        }
        try {
            unregisterReceiver(mLocalReceiver);
        } catch (Exception ignored) {
        }
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        int code = event.getKeyCode();
        // Consume raw Meta+P so it never double-cycles with sheng-winp-hotkey or leaks
        if (code == KeyEvent.KEYCODE_P && event.isMetaPressed()) {
            return true;
        }
        if (event.getAction() == KeyEvent.ACTION_DOWN) {
            if (code == KeyEvent.KEYCODE_DPAD_DOWN || code == KeyEvent.KEYCODE_TAB) {
                cycleSelection(+1, false);
                return true;
            }
            if (code == KeyEvent.KEYCODE_DPAD_UP) {
                cycleSelection(-1, false);
                return true;
            }
            if (code == KeyEvent.KEYCODE_ENTER
                    || code == KeyEvent.KEYCODE_NUMPAD_ENTER
                    || code == KeyEvent.KEYCODE_DPAD_CENTER
                    || code == KeyEvent.KEYCODE_SPACE) {
                cancelAutoApply();
                commitSelection(false);
                return true;
            }
            if (code == KeyEvent.KEYCODE_ESCAPE || code == KeyEvent.KEYCODE_BACK) {
                cancelAutoApply();
                finish();
                overridePendingTransition(0, 0);
                return true;
            }
        }
        return super.dispatchKeyEvent(event);
    }

    private void configureWindow() {
        Window w = getWindow();
        if (!isInMultiWindowMode()) {
            w.setLayout(WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.MATCH_PARENT);
            w.setDecorFitsSystemWindows(false);
        }
    }

    private View buildContentView() {
        boolean freeform = isInMultiWindowMode();

        FrameLayout scrim = new FrameLayout(this);
        scrim.setLayoutParams(new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        if (freeform) {
            scrim.setBackgroundColor(mTheme.surfaceContainerLow);
        } else {
            scrim.setOnClickListener(v -> {
                cancelAutoApply();
                finish();
                overridePendingTransition(0, 0);
            });
        }

        DisplayMetrics dm = getResources().getDisplayMetrics();
        int panelWidth = freeform
                ? ViewGroup.LayoutParams.MATCH_PARENT
                : Math.min(dp(392), Math.max(dp(304), dm.widthPixels - dp(32)));

        mPanel = new LinearLayout(this);
        mPanel.setOrientation(LinearLayout.VERTICAL);
        mPanel.setPadding(dp(20), dp(16), dp(20), dp(16));
        mPanel.setClickable(true);
        if (freeform) {
            mPanel.setBackgroundColor(mTheme.surfaceContainerLow);
        } else {
            // M3 Modal Side Sheet surface (28dp radius, tonal surfaceContainerHigh, subtle outlineVariant hairline)
            mPanel.setElevation(dp(12));
            mPanel.setBackground(M3Theme.shape(
                    mTheme.surfaceContainerHigh, dp(28), dp(1), mTheme.outlineVariant));
        }

        // Header Row: "投影" + "Win+P" M3 pill + live status chip
        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        TextView title = new TextView(this);
        title.setText(R.string.winp_title);
        title.setTextColor(mTheme.onSurface);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        title.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        header.addView(title);

        TextView kbdPill = new TextView(this);
        kbdPill.setText("Win+P");
        kbdPill.setTextColor(mTheme.onSurfaceVariant);
        kbdPill.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        kbdPill.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
        kbdPill.setPadding(dp(8), dp(3), dp(8), dp(3));
        kbdPill.setBackground(M3Theme.shape(mTheme.surfaceContainerHighest, dp(999), 0, 0));
        LinearLayout.LayoutParams kbdLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        kbdLp.leftMargin = dp(8);
        header.addView(kbdPill, kbdLp);

        header.addView(new View(this), new LinearLayout.LayoutParams(0, 1, 1f));

        mStatusBadge = new TextView(this);
        mStatusBadge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        mStatusBadge.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mStatusBadge.setPadding(dp(11), dp(4), dp(11), dp(4));
        header.addView(mStatusBadge);
        mPanel.addView(header);

        // Live monitor spec line
        mStatusDetail = new TextView(this);
        mStatusDetail.setTextColor(mTheme.onSurfaceVariant);
        mStatusDetail.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        LinearLayout.LayoutParams detailLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        detailLp.topMargin = dp(6);
        detailLp.bottomMargin = dp(12);
        mPanel.addView(mStatusDetail, detailLp);

        // M3 Error Container emergency restore banner when internal tablet display is OFF
        TextView restoreBtn = new TextView(this);
        restoreBtn.setText("平板屏幕已关闭 · 点击立即恢复");
        restoreBtn.setTextColor(mTheme.onErrorContainer);
        restoreBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        restoreBtn.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        restoreBtn.setGravity(Gravity.CENTER);
        restoreBtn.setPadding(dp(14), dp(10), dp(14), dp(10));
        restoreBtn.setBackground(M3Theme.rippleShape(
                mTheme.errorContainer, mTheme.rippleColorOn(mTheme.onErrorContainer),
                dp(18), 0, 0));
        restoreBtn.setOnClickListener(v -> {
            cancelAutoApply();
            StateStore.writeCommand(this, StateStore.MODE_EXTEND, mState.freq, "restore_internal");
            Toast.makeText(this, "正在恢复平板屏幕…", Toast.LENGTH_SHORT).show();
            finish();
            overridePendingTransition(0, 0);
        });
        LinearLayout.LayoutParams restoreLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        restoreLp.bottomMargin = dp(10);
        restoreBtn.setVisibility(View.GONE);
        mRestoreBanner = restoreBtn;
        mPanel.addView(restoreBtn, restoreLp);

        // Scrollable 4-mode M3 list + compact Quick Controls card
        ScrollView sv = new ScrollView(this);
        sv.setOverScrollMode(View.OVER_SCROLL_NEVER);
        LinearLayout list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);
        sv.addView(list);

        for (int i = 0; i < StateStore.MODES.length; i++) {
            View row = buildModeRow(i, StateStore.MODES[i]);
            LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            if (i < StateStore.MODES.length - 1) {
                rlp.bottomMargin = dp(8);
            }
            list.addView(row, rlp);
        }

        // Compact M3 Quick Controls Card (Primary Display pill + External Brightness slider)
        list.addView(buildQuickControlCard());

        LinearLayout.LayoutParams svLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        mPanel.addView(sv, svLp);

        // Footer: keyboard hint + M3 tonal pill "更多设置"
        LinearLayout footer = new LinearLayout(this);
        footer.setOrientation(LinearLayout.HORIZONTAL);
        footer.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams footerLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        footerLp.topMargin = dp(14);

        mHintText = new TextView(this);
        mHintText.setTextColor(mTheme.onSurfaceVariant);
        mHintText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        LinearLayout.LayoutParams hintLp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        hintLp.rightMargin = dp(10);
        footer.addView(mHintText, hintLp);

        TextView moreBtn = new TextView(this);
        moreBtn.setText("更多设置");
        moreBtn.setTextColor(mTheme.onSecondaryContainer);
        moreBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        moreBtn.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        moreBtn.setPadding(dp(14), dp(8), dp(14), dp(8));
        moreBtn.setBackground(M3Theme.rippleShape(
                mTheme.secondaryContainer, mTheme.rippleColorOn(mTheme.onSecondaryContainer),
                dp(999), 0, 0));
        moreBtn.setOnClickListener(v -> {
            cancelAutoApply();
            Intent i = new Intent(this, MainActivity.class);
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
            startActivity(i);
            finish();
            overridePendingTransition(0, 0);
        });
        footer.addView(moreBtn);
        mPanel.addView(footer, footerLp);

        FrameLayout.LayoutParams panelLp;
        if (freeform) {
            panelLp = new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT);
        } else {
            panelLp = new FrameLayout.LayoutParams(
                    panelWidth, ViewGroup.LayoutParams.WRAP_CONTENT,
                    Gravity.END | Gravity.CENTER_VERTICAL);
            panelLp.setMargins(dp(16), dp(20), dp(20), dp(20));
        }
        scrim.addView(mPanel, panelLp);

        scrim.setOnApplyWindowInsetsListener((v, insets) -> {
            android.graphics.Insets bars = insets.getInsets(
                    WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            if (freeform) {
                v.setPadding(0, 0, 0, 0);
            } else {
                v.setPadding(bars.left, bars.top, bars.right, bars.bottom);
            }
            return insets;
        });

        return scrim;
    }

    private View buildQuickControlCard() {
        mQuickControlCard = new LinearLayout(this);
        mQuickControlCard.setOrientation(LinearLayout.VERTICAL);
        mQuickControlCard.setPadding(dp(14), dp(12), dp(14), dp(10));
        mQuickControlCard.setBackground(M3Theme.shape(mTheme.surfaceContainer, dp(20), 0, 0));
        LinearLayout.LayoutParams cardLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        cardLp.topMargin = dp(10);
        mQuickControlCard.setLayoutParams(cardLp);

        // 1. Primary Display quick toggle row (Extend mode only)
        mQuickPrimaryRow = new LinearLayout(this);
        mQuickPrimaryRow.setOrientation(LinearLayout.HORIZONTAL);
        mQuickPrimaryRow.setGravity(Gravity.CENTER_VERTICAL);

        TextView priLabel = new TextView(this);
        priLabel.setText("主显示器");
        priLabel.setTextColor(mTheme.onSurface);
        priLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        priLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mQuickPrimaryRow.addView(priLabel, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        LinearLayout priTrack = new LinearLayout(this);
        priTrack.setOrientation(LinearLayout.HORIZONTAL);
        priTrack.setPadding(dp(3), dp(3), dp(3), dp(3));
        priTrack.setBackground(M3Theme.shape(mTheme.surfaceContainerHighest, dp(999), 0, 0));

        mQuickPrimaryInternal = buildCompactPill("内置屏幕", () -> onSelectQuickPrimary(StateStore.PRIMARY_INTERNAL));
        mQuickPrimaryExternal = buildCompactPill("外接屏", () -> onSelectQuickPrimary(StateStore.PRIMARY_EXTERNAL));
        LinearLayout.LayoutParams p1 = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        p1.rightMargin = dp(2);
        priTrack.addView(mQuickPrimaryInternal, p1);
        priTrack.addView(mQuickPrimaryExternal);
        mQuickPrimaryRow.addView(priTrack);

        mQuickControlCard.addView(mQuickPrimaryRow);

        // Divider between Primary Display and Brightness
        mQuickDivider = new View(this);
        mQuickDivider.setBackgroundColor(mTheme.outlineVariant);
        LinearLayout.LayoutParams divLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
        divLp.topMargin = dp(10);
        divLp.bottomMargin = dp(10);
        mQuickControlCard.addView(mQuickDivider, divLp);

        // 2. External Brightness compact slider
        LinearLayout brHeader = new LinearLayout(this);
        brHeader.setOrientation(LinearLayout.HORIZONTAL);
        brHeader.setGravity(Gravity.CENTER_VERTICAL);

        mQuickBrightnessIcon = new OsdIconView(this, OsdIconView.ICON_BRIGHTNESS);
        mQuickBrightnessIcon.setColor(mTheme.primary);
        LinearLayout.LayoutParams iconLp = new LinearLayout.LayoutParams(dp(18), dp(18));
        iconLp.rightMargin = dp(8);
        brHeader.addView(mQuickBrightnessIcon, iconLp);

        TextView brLabel = new TextView(this);
        brLabel.setText("外接亮度");
        brLabel.setTextColor(mTheme.onSurface);
        brLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        brLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        brHeader.addView(brLabel);

        mQuickBackendChip = new TextView(this);
        mQuickBackendChip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f);
        mQuickBackendChip.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mQuickBackendChip.setPadding(dp(7), dp(2), dp(7), dp(2));
        LinearLayout.LayoutParams chipLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        chipLp.leftMargin = dp(7);
        brHeader.addView(mQuickBackendChip, chipLp);

        brHeader.addView(new View(this), new LinearLayout.LayoutParams(0, 1, 1f));

        mQuickBrightnessPct = new TextView(this);
        mQuickBrightnessPct.setTextColor(mTheme.onSurface);
        mQuickBrightnessPct.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        mQuickBrightnessPct.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mQuickBrightnessPct.setFontFeatureSettings("tnum");
        brHeader.addView(mQuickBrightnessPct);
        mQuickControlCard.addView(brHeader);

        mQuickBrightnessSlider = new M3SliderView(this);
        mQuickBrightnessSlider.setCompact(true);
        mQuickBrightnessSlider.applyTheme(mTheme);
        mQuickBrightnessSlider.setRange(StateStore.EXT_BRIGHTNESS_MIN, StateStore.EXT_BRIGHTNESS_MAX);
        mQuickBrightnessSlider.setStepSize(5);
        mQuickBrightnessSlider.setOnValueChangeListener(new M3SliderView.OnValueChangeListener() {
            @Override
            public void onStartTrackingTouch(int value) {
                cancelAutoApply();
                mDraggingBrightness = true;
                mBrightnessThrottle.reset();
            }

            @Override
            public void onValueChanged(int value, boolean fromUser) {
                if (!fromUser) return;
                cancelAutoApply();
                mLocalBrightness = value;
                mLastUserBrightnessMs = SystemClock.uptimeMillis();
                mQuickBrightnessPct.setText(value + "%");
                mQuickBrightnessIcon.setLevel((value - StateStore.EXT_BRIGHTNESS_MIN) / 90f);
                mBrightnessThrottle.stream(StateStore.OSD_TARGET_EXTERNAL, value, false);
            }

            @Override
            public void onStopTrackingTouch(int value) {
                mDraggingBrightness = false;
                mLocalBrightness = value;
                mLastUserBrightnessMs = SystemClock.uptimeMillis();
                mQuickBrightnessPct.setText(value + "%");
                mQuickBrightnessIcon.setLevel((value - StateStore.EXT_BRIGHTNESS_MIN) / 90f);
                mBrightnessThrottle.stream(StateStore.OSD_TARGET_EXTERNAL, value, true);
            }
        });
        LinearLayout.LayoutParams slLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(32));
        slLp.topMargin = dp(4);
        mQuickControlCard.addView(mQuickBrightnessSlider, slLp);

        return mQuickControlCard;
    }

    private TextView buildCompactPill(String text, Runnable onClick) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        tv.setPadding(dp(11), dp(5), dp(11), dp(5));
        tv.setOnClickListener(v -> onClick.run());
        return tv;
    }

    private void onSelectQuickPrimary(String primary) {
        cancelAutoApply();
        if (!mState.connected || !StateStore.MODE_EXTEND.equals(mState.mode)) return;
        mOptimisticPrimary = primary;
        mOptimisticPrimaryUntilMs = SystemClock.uptimeMillis() + OPTIMISTIC_HOLD_MS;
        mState.primary = primary;
        StateStore.writePrimaryCommand(this, primary);
        mStatusDetail.setText(StateStore.formatMonitorSpec(mState));
        updateQuickControls();
        String msg = StateStore.PRIMARY_EXTERNAL.equals(primary)
                ? "主显示器已切换为：外接显示器"
                : "主显示器已切换为：内置屏幕";
        Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
    }

    private View buildModeRow(final int index, final String mode) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(12), dp(11), dp(14), dp(11));

        // M3 tonal icon badge
        FrameLayout iconBadge = new FrameLayout(this);
        ModeIconView icon = new ModeIconView(this, mode);
        FrameLayout.LayoutParams ivLp = new FrameLayout.LayoutParams(
                dp(28), dp(20), Gravity.CENTER);
        iconBadge.addView(icon, ivLp);
        LinearLayout.LayoutParams iconLp = new LinearLayout.LayoutParams(dp(42), dp(42));
        iconLp.rightMargin = dp(12);
        row.addView(iconBadge, iconLp);

        LinearLayout texts = new LinearLayout(this);
        texts.setOrientation(LinearLayout.VERTICAL);

        TextView name = new TextView(this);
        name.setText(StateStore.modeLabel(mode));
        name.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15.5f);
        name.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        texts.addView(name);

        TextView desc = new TextView(this);
        desc.setText(StateStore.shortModeDesc(mode));
        desc.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        dlp.topMargin = dp(2);
        texts.addView(desc, dlp);

        row.addView(texts, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        TextView badge = new TextView(this);
        badge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        badge.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        badge.setPadding(dp(9), dp(4), dp(9), dp(4));
        LinearLayout.LayoutParams badgeLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        badgeLp.leftMargin = dp(8);
        row.addView(badge, badgeLp);

        row.setOnClickListener(v -> {
            cancelAutoApply();
            mSelectedIndex = index;
            updateHeaderAndRows();
            commitSelection(false);
        });

        mRowViews[index] = row;
        mIconBadges[index] = iconBadge;
        mRowIcons[index] = icon;
        mRowTitles[index] = name;
        mRowDescs[index] = desc;
        mRowBadges[index] = badge;
        return row;
    }

    private void animatePanelIn() {
        if (isInMultiWindowMode()) return;
        mPanel.setTranslationX(dp(44));
        mPanel.setAlpha(0f);
        mPanel.animate()
                .translationX(0f)
                .alpha(1f)
                .setDuration(150)
                .setInterpolator(new DecelerateInterpolator())
                .start();
    }

    private void cycleSelection(int delta, boolean armAutoApply) {
        int len = StateStore.MODES.length;
        int next = mSelectedIndex;
        for (int step = 0; step < len; step++) {
            next = (next + delta + len) % len;
            String candidate = StateStore.MODES[next];
            if (StateStore.MODE_EXTERNAL_ONLY.equals(candidate) && !mState.connected) {
                continue;
            }
            break;
        }
        mSelectedIndex = next;

        mHandler.removeCallbacks(mAutoApplyRunnable);
        mAutoApplyArmed = armAutoApply;
        if (armAutoApply) {
            mHandler.postDelayed(mAutoApplyRunnable, AUTO_APPLY_DELAY_MS);
        }
        updateHeaderAndRows();
    }

    private void cancelAutoApply() {
        mHandler.removeCallbacks(mAutoApplyRunnable);
        mAutoApplyArmed = false;
    }

    private void commitSelection(boolean fromAutoApply) {
        String mode = StateStore.MODES[mSelectedIndex];
        if (StateStore.MODE_EXTERNAL_ONLY.equals(mode) && !mState.connected) {
            Toast.makeText(this, "未检测到外接显示器，无法启用“仅外接”模式", Toast.LENGTH_SHORT).show();
            return;
        }

        if (!mode.equals(mState.mode) || !fromAutoApply) {
            StateStore.writeCommand(this, mode, mState.freq, null);
            String msg = "已切换为：" + StateStore.modeLabel(mode);
            if (StateStore.MODE_EXTERNAL_ONLY.equals(mode)) {
                msg += "（再按 Win+P 或拔线可恢复平板）";
            }
            Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
        }
        mHandler.postDelayed(() -> {
            if (!isFinishing()) {
                finish();
                overridePendingTransition(0, 0);
            }
        }, 120);
    }

    private void updateHeaderAndRows() {
        if (mOptimisticPrimary != null && SystemClock.uptimeMillis() < mOptimisticPrimaryUntilMs) {
            mState.primary = mOptimisticPrimary;
        }
        if (mState.connected) {
            if (StateStore.MODE_DISABLED.equals(mState.mode)) {
                mStatusBadge.setBackground(M3Theme.shape(mTheme.tertiaryContainer, dp(999), 0, 0));
                mStatusBadge.setTextColor(mTheme.onTertiaryContainer);
                mStatusBadge.setText("● 已停用");
            } else {
                mStatusBadge.setBackground(M3Theme.shape(mTheme.primaryContainer, dp(999), 0, 0));
                mStatusBadge.setTextColor(mTheme.onPrimaryContainer);
                mStatusBadge.setText("● 已连接");
            }
            mStatusDetail.setText(StateStore.formatMonitorSpec(mState));
        } else {
            mStatusBadge.setBackground(M3Theme.shape(mTheme.surfaceContainerHighest, dp(999), 0, 0));
            mStatusBadge.setTextColor(mTheme.onSurfaceVariant);
            mStatusBadge.setText("未连接");
            mStatusDetail.setText("未检测到外接显示器（可预设插入后的默认模式）");
        }
        mRestoreBanner.setVisibility(mState.internalOff ? View.VISIBLE : View.GONE);

        int unselectedCardBg = mTheme.surfaceContainer;

        for (int i = 0; i < StateStore.MODES.length; i++) {
            String mode = StateStore.MODES[i];
            boolean isSelected = (i == mSelectedIndex);
            boolean isActive = mode.equals(mState.mode);
            boolean unavailable = StateStore.MODE_EXTERNAL_ONLY.equals(mode) && !mState.connected;

            int cardBg = isSelected ? mTheme.primaryContainer : unselectedCardBg;
            int contentColor = isSelected ? mTheme.onPrimaryContainer : mTheme.onSurface;
            int subColor = isSelected
                    ? M3Theme.withAlpha(mTheme.onPrimaryContainer, 210)
                    : mTheme.onSurfaceVariant;
            int strokePx = (isSelected && !isActive) ? dp(1.5f) : 0;

            mRowViews[i].setBackground(M3Theme.rippleShape(
                    cardBg, mTheme.rippleColorOn(contentColor), dp(20), strokePx, mTheme.primary));
            mRowViews[i].setAlpha(unavailable ? 0.50f : 1.0f);

            int iconBadgeBg = isSelected ? mTheme.primary : mTheme.surfaceContainerHighest;
            mIconBadges[i].setBackground(M3Theme.shape(iconBadgeBg, dp(14), 0, 0));

            int iconActive = isSelected ? mTheme.onPrimary : mTheme.onSurface;
            int iconMuted = isSelected
                    ? M3Theme.withAlpha(mTheme.onPrimary, 120)
                    : M3Theme.withAlpha(mTheme.onSurfaceVariant, 130);
            int iconFill = M3Theme.withAlpha(iconActive, isSelected ? 52 : 34);
            mRowIcons[i].setColors(iconActive, iconMuted, iconFill, iconBadgeBg);

            mRowTitles[i].setTextColor(contentColor);
            mRowDescs[i].setTextColor(subColor);

            if (isActive && isSelected) {
                mRowBadges[i].setVisibility(View.VISIBLE);
                mRowBadges[i].setText("✓ 当前");
                mRowBadges[i].setTextColor(mTheme.onPrimary);
                mRowBadges[i].setBackground(M3Theme.shape(mTheme.primary, dp(999), 0, 0));
            } else if (isSelected) {
                mRowBadges[i].setVisibility(View.VISIBLE);
                mRowBadges[i].setText("切换");
                mRowBadges[i].setTextColor(mTheme.onPrimary);
                mRowBadges[i].setBackground(M3Theme.shape(mTheme.primary, dp(999), 0, 0));
            } else if (isActive) {
                mRowBadges[i].setVisibility(View.VISIBLE);
                mRowBadges[i].setText("当前");
                mRowBadges[i].setTextColor(mTheme.onSurfaceVariant);
                mRowBadges[i].setBackground(M3Theme.shape(mTheme.surfaceContainerHighest, dp(999), 0, 0));
            } else {
                mRowBadges[i].setVisibility(View.GONE);
            }
        }

        updateQuickControls();

        String selLabel = StateStore.modeLabel(StateStore.MODES[mSelectedIndex]);
        if (mAutoApplyArmed) {
            mHintText.setText("即将切换为「" + selLabel + "」… Win+P 切换 · Esc 取消");
            mHintText.setTextColor(mTheme.primary);
        } else {
            mHintText.setText("Win+P / ↑↓ 切换 · Enter 确认 · Esc 取消");
            mHintText.setTextColor(mTheme.onSurfaceVariant);
        }
    }

    private void updateQuickControls() {
        boolean showCard = mState.connected && !StateStore.MODE_DISABLED.equals(mState.mode);
        mQuickControlCard.setVisibility(showCard ? View.VISIBLE : View.GONE);
        if (!showCard) return;

        boolean showPrimary = StateStore.MODE_EXTEND.equals(mState.mode);
        mQuickPrimaryRow.setVisibility(showPrimary ? View.VISIBLE : View.GONE);
        mQuickDivider.setVisibility(showPrimary ? View.VISIBLE : View.GONE);

        if (showPrimary) {
            boolean isExternal = StateStore.PRIMARY_EXTERNAL.equals(mState.primary);
            styleCompactPill(mQuickPrimaryInternal, !isExternal);
            styleCompactPill(mQuickPrimaryExternal, isExternal);
        }

        boolean isDdc = StateStore.BACKEND_DDC.equals(mState.extBrightnessBackend);
        mQuickBackendChip.setText(StateStore.backendShortLabel(mState.extBrightnessBackend));
        int chipBg = isDdc ? mTheme.tertiaryContainer : mTheme.secondaryContainer;
        int chipFg = isDdc ? mTheme.onTertiaryContainer : mTheme.onSecondaryContainer;
        mQuickBackendChip.setBackground(M3Theme.shape(chipBg, dp(999), 0, 0));
        mQuickBackendChip.setTextColor(chipFg);

        long now = SystemClock.uptimeMillis();
        int displayVal = (mDraggingBrightness || (now - mLastUserBrightnessMs) < OPTIMISTIC_HOLD_MS)
                ? mLocalBrightness
                : mState.extBrightness;
        if (!mDraggingBrightness) {
            mQuickBrightnessSlider.setValue(displayVal, false);
        }
        mQuickBrightnessPct.setText(displayVal + "%");
        mQuickBrightnessIcon.setLevel((displayVal - StateStore.EXT_BRIGHTNESS_MIN) / 90f);
    }

    private void styleCompactPill(TextView tv, boolean selected) {
        int bg = selected ? mTheme.primaryContainer : Color.TRANSPARENT;
        int fg = selected ? mTheme.onPrimaryContainer : mTheme.onSurfaceVariant;
        tv.setBackground(M3Theme.rippleShape(bg, mTheme.rippleColorOn(fg), dp(999), 0, 0));
        tv.setTextColor(fg);
    }

    private int dp(float v) {
        return M3Theme.dp(this, v);
    }
}
