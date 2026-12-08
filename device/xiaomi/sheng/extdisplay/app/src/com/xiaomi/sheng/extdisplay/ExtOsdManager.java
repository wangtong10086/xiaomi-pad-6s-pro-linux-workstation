package com.xiaomi.sheng.extdisplay;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.content.Context;
import android.content.res.Configuration;
import android.graphics.PixelFormat;
import android.graphics.Typeface;
import android.hardware.display.DisplayManager;
import android.media.AudioManager;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.text.TextUtils;
import android.util.Log;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.view.animation.AccelerateInterpolator;
import android.view.animation.DecelerateInterpolator;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * Interactive Material Design 3 rounded-capsule OSD rendered directly on the target
 * external display (Display != 0) via DisplayContext + WindowContext(TYPE_APPLICATION_OVERLAY).
 *
 * Key guarantees:
 * - Never steals keyboard focus (FLAG_NOT_FOCUSABLE | FLAG_NOT_TOUCH_MODAL).
 * - Interactive mouse-draggable MD3 slider + clickable mute toggle button + scroll-wheel step.
 * - Auto-dismisses after 2.5s of inactivity, cleanly pausing while mouse hovers or drags.
 * - Immediately hides and stays suppressed whenever Linux Desktop is foreground.
 */
public final class ExtOsdManager {
    private static final String TAG = "ShengExtOsd";
    private static final long AUTO_DISMISS_MS = 2500L;
    private static final long HOVER_EXIT_DISMISS_MS = 1800L;

    private static volatile ExtOsdManager sInstance;

    private final Context mAppCtx;
    private final Handler mMainHandler = new Handler(Looper.getMainLooper());
    private final StateStore.BrightnessThrottle mBrightnessThrottle;

    private WindowManager mWindowManager;
    private Context mWindowCtx;
    private M3Theme mTheme;
    private FrameLayout mOverlayRoot;
    private LinearLayout mCapsule;
    private FrameLayout mIconButton;
    private OsdIconView mIconView;
    private TextView mTitleView;
    private TextView mBackendChip;
    private M3SliderView mSlider;
    private TextView mValueView;

    private int mAttachedDisplayId = Display.INVALID_DISPLAY;
    private int mAttachedNightMode = -1;
    private String mCurrentType = StateStore.OSD_TYPE_BRIGHTNESS;
    private String mCurrentTarget = StateStore.OSD_TARGET_EXTERNAL;
    private String mCurrentBackend = StateStore.BACKEND_HWC;
    private int mCurrentValue = 100;
    private boolean mCurrentMuted = false;
    private int mLastStreamedVolIndex = -1;
    private int mLastNonZeroVolIndex = -1;

    private boolean mHovering = false;
    private boolean mDragging = false;
    private boolean mDismissing = false;

    private final Runnable mAutoDismissRunnable = this::dismissAnimated;

    private ExtOsdManager(Context context) {
        mAppCtx = context.getApplicationContext();
        mBrightnessThrottle = new StateStore.BrightnessThrottle(mAppCtx);
    }

    public static ExtOsdManager get(Context context) {
        if (sInstance == null) {
            synchronized (ExtOsdManager.class) {
                if (sInstance == null) {
                    sInstance = new ExtOsdManager(context);
                }
            }
        }
        return sInstance;
    }

    public void showOsd(
            String type,
            int displayId,
            int value,
            boolean hasValue,
            boolean muted,
            boolean hasMuted,
            String target,
            String label,
            String backend) {
        runOnMain(() -> showOsdMain(
                type, displayId, value, hasValue, muted, hasMuted, target, label, backend));
    }

    public void dismissImmediate() {
        runOnMain(this::removeWindowImmediate);
    }

    public void onDisplayRemoved(int displayId) {
        runOnMain(() -> {
            if (mAttachedDisplayId == displayId || displayId != Display.DEFAULT_DISPLAY) {
                removeWindowImmediate();
            }
        });
    }

    public void onConfigurationChanged() {
        runOnMain(() -> {
            if (mOverlayRoot != null) {
                int night = currentNightMode();
                if (night != mAttachedNightMode) {
                    // Rebuild lazily on next update, or immediately refresh colors
                    mTheme = new M3Theme(mAppCtx);
                    mAttachedNightMode = night;
                    restyleExistingCapsule();
                }
            }
        });
    }

    private void runOnMain(Runnable r) {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            r.run();
        } else {
            mMainHandler.post(r);
        }
    }

    private int currentNightMode() {
        return mAppCtx.getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK;
    }

    private void showOsdMain(
            String type,
            int displayId,
            int value,
            boolean hasValue,
            boolean muted,
            boolean hasMuted,
            String target,
            String label,
            String backend) {
        StateStore.DisplayState st = StateStore.readState(mAppCtx);
        if (st.linuxForeground) {
            Log.i(TAG, "Linux foreground active; suppressing Android OSD");
            removeWindowImmediate();
            return;
        }

        if (!Settings.canDrawOverlays(mAppCtx)) {
            Log.w(TAG, "SYSTEM_ALERT_WINDOW not granted; skipping OSD display");
            return;
        }

        Display targetDisplay = resolveTargetDisplay(displayId);
        if (targetDisplay == null) {
            removeWindowImmediate();
            return;
        }
        int resolvedId = targetDisplay.getDisplayId();
        int nightMode = currentNightMode();

        String normalizedType = StateStore.OSD_TYPE_VOLUME.equals(type)
                ? StateStore.OSD_TYPE_VOLUME
                : StateStore.OSD_TYPE_BRIGHTNESS;

        boolean createdNow = false;
        if (mOverlayRoot == null
                || mAttachedDisplayId != resolvedId
                || mAttachedNightMode != nightMode) {
            removeWindowImmediate();
            if (!attachWindow(targetDisplay, nightMode)) {
                return;
            }
            createdNow = true;
        } else if (mDismissing) {
            mDismissing = false;
            mCapsule.animate().setListener(null).cancel();
            mCapsule.setAlpha(1f);
            mCapsule.setTranslationY(0f);
        }

        mCurrentType = normalizedType;
        if (StateStore.OSD_TYPE_VOLUME.equals(normalizedType)) {
            bindVolume(value, hasValue, muted, hasMuted, label, !createdNow);
        } else {
            bindBrightness(st, value, hasValue, target, label, backend, !createdNow);
        }

        if (createdNow) {
            animateIn();
        }
        scheduleAutoDismiss(AUTO_DISMISS_MS);
    }

    private Display resolveTargetDisplay(int requestedId) {
        DisplayManager dm = mAppCtx.getSystemService(DisplayManager.class);
        if (dm == null) return null;
        if (requestedId > Display.DEFAULT_DISPLAY) {
            Display d = dm.getDisplay(requestedId);
            if (d != null && d.getState() != Display.STATE_OFF) {
                return d;
            }
        }
        Display ext = StateStore.findExternalDisplay(mAppCtx);
        if (ext != null) return ext;
        if (requestedId >= 0) {
            return dm.getDisplay(requestedId);
        }
        return null;
    }

    private boolean attachWindow(Display targetDisplay, int nightMode) {
        try {
            Context displayCtx = mAppCtx.createDisplayContext(targetDisplay);
            Context winCtx = displayCtx.createWindowContext(
                    WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY, null);
            WindowManager wm = winCtx.getSystemService(WindowManager.class);
            if (wm == null) return false;

            mWindowCtx = winCtx;
            mWindowManager = wm;
            // Read Monet dynamic color & light/dark state from mAppCtx so dark mode always matches system
            mTheme = new M3Theme(mAppCtx);
            mAttachedDisplayId = targetDisplay.getDisplayId();
            mAttachedNightMode = nightMode;
            mHovering = false;
            mDragging = false;
            mDismissing = false;

            buildCapsuleViews(winCtx);

            WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                    WindowManager.LayoutParams.WRAP_CONTENT,
                    WindowManager.LayoutParams.WRAP_CONTENT,
                    WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                    WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                            | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                            | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                            | WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED,
                    PixelFormat.TRANSLUCENT);
            lp.gravity = Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL;
            lp.y = dp(winCtx, 72);
            lp.setTitle("ShengExtOsd");

            wm.addView(mOverlayRoot, lp);
            return true;
        } catch (Throwable t) {
            Log.e(TAG, "Failed to attach external OSD overlay on display "
                    + targetDisplay.getDisplayId(), t);
            removeWindowImmediate();
            return false;
        }
    }

    private void buildCapsuleViews(Context ctx) {
        mOverlayRoot = new FrameLayout(ctx);
        mOverlayRoot.setClipChildren(false);
        mOverlayRoot.setClipToPadding(false);
        // Padding leaves room for elevation shadow without clipping
        int shadowPad = dp(ctx, 16);
        mOverlayRoot.setPadding(shadowPad, shadowPad, shadowPad, shadowPad);
        mOverlayRoot.setOnHoverListener((v, event) -> {
            if (event.getActionMasked() == MotionEvent.ACTION_HOVER_EXIT) {
                mHovering = false;
                if (!mDragging) {
                    scheduleAutoDismiss(HOVER_EXIT_DISMISS_MS);
                }
            }
            return false;
        });

        mCapsule = new LinearLayout(ctx) {
            @Override
            public boolean dispatchHoverEvent(MotionEvent event) {
                int action = event.getActionMasked();
                if (action == MotionEvent.ACTION_HOVER_ENTER
                        || action == MotionEvent.ACTION_HOVER_MOVE) {
                    mHovering = true;
                    cancelAutoDismiss();
                } else if (action == MotionEvent.ACTION_HOVER_EXIT) {
                    mHovering = false;
                    if (!mDragging) {
                        scheduleAutoDismiss(HOVER_EXIT_DISMISS_MS);
                    }
                }
                return super.dispatchHoverEvent(event);
            }
        };
        mCapsule.setOrientation(LinearLayout.HORIZONTAL);
        mCapsule.setGravity(Gravity.CENTER_VERTICAL);
        mCapsule.setPadding(dp(ctx, 14), dp(ctx, 12), dp(ctx, 18), dp(ctx, 12));
        mCapsule.setElevation(dp(ctx, 12));
        mCapsule.setBackground(M3Theme.shape(
                mTheme.surfaceContainerHigh, dp(ctx, 30), dp(ctx, 1), mTheme.outlineVariant));

        // Left circular tonal icon / mute button (44dp)
        mIconButton = new FrameLayout(ctx);
        mIconView = new OsdIconView(ctx);
        FrameLayout.LayoutParams ivLp = new FrameLayout.LayoutParams(
                dp(ctx, 22), dp(ctx, 22), Gravity.CENTER);
        mIconButton.addView(mIconView, ivLp);
        mIconButton.setOnClickListener(v -> onIconClicked());
        LinearLayout.LayoutParams btnLp = new LinearLayout.LayoutParams(dp(ctx, 44), dp(ctx, 44));
        btnLp.rightMargin = dp(ctx, 14);
        mCapsule.addView(mIconButton, btnLp);

        // Center column: header (label + optional backend chip) + interactive MD3 slider
        LinearLayout center = new LinearLayout(ctx);
        center.setOrientation(LinearLayout.VERTICAL);

        LinearLayout topRow = new LinearLayout(ctx);
        topRow.setOrientation(LinearLayout.HORIZONTAL);
        topRow.setGravity(Gravity.CENTER_VERTICAL);

        mTitleView = new TextView(ctx);
        mTitleView.setTextColor(mTheme.onSurface);
        mTitleView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        mTitleView.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mTitleView.setSingleLine(true);
        mTitleView.setEllipsize(TextUtils.TruncateAt.END);
        topRow.addView(mTitleView, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        mBackendChip = new TextView(ctx);
        mBackendChip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f);
        mBackendChip.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mBackendChip.setPadding(dp(ctx, 7), dp(ctx, 2), dp(ctx, 7), dp(ctx, 2));
        mBackendChip.setBackground(M3Theme.shape(mTheme.surfaceContainerHighest, dp(ctx, 999), 0, 0));
        mBackendChip.setTextColor(mTheme.onSurfaceVariant);
        LinearLayout.LayoutParams chipLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        chipLp.leftMargin = dp(ctx, 8);
        topRow.addView(mBackendChip, chipLp);

        center.addView(topRow, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        mSlider = new M3SliderView(ctx);
        mSlider.setCompact(true);
        mSlider.applyTheme(mTheme);
        mSlider.setOnValueChangeListener(new M3SliderView.OnValueChangeListener() {
            @Override
            public void onStartTrackingTouch(int value) {
                mDragging = true;
                mBrightnessThrottle.reset();
                mLastStreamedVolIndex = -1;
                cancelAutoDismiss();
            }

            @Override
            public void onValueChanged(int value, boolean fromUser) {
                if (!fromUser) return;
                cancelAutoDismiss();
                onSliderDragged(value, false);
            }

            @Override
            public void onStopTrackingTouch(int value) {
                mDragging = false;
                onSliderDragged(value, true);
                if (!mHovering) {
                    scheduleAutoDismiss(AUTO_DISMISS_MS);
                }
            }
        });
        LinearLayout.LayoutParams sliderLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(ctx, 32));
        sliderLp.topMargin = dp(ctx, 2);
        center.addView(mSlider, sliderLp);

        LinearLayout.LayoutParams centerLp = new LinearLayout.LayoutParams(
                dp(ctx, 232), ViewGroup.LayoutParams.WRAP_CONTENT);
        mCapsule.addView(center, centerLp);

        // Right percentage readout (tabular figures so digits never jitter)
        mValueView = new TextView(ctx);
        mValueView.setTextColor(mTheme.onSurface);
        mValueView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f);
        mValueView.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        mValueView.setFontFeatureSettings("tnum");
        mValueView.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams valLp = new LinearLayout.LayoutParams(
                dp(ctx, 46), ViewGroup.LayoutParams.WRAP_CONTENT);
        valLp.leftMargin = dp(ctx, 10);
        mCapsule.addView(mValueView, valLp);

        mOverlayRoot.addView(mCapsule, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
    }

    private void restyleExistingCapsule() {
        if (mCapsule == null || mWindowCtx == null || mTheme == null) return;
        mCapsule.setBackground(M3Theme.shape(
                mTheme.surfaceContainerHigh, dp(mWindowCtx, 30), dp(mWindowCtx, 1), mTheme.outlineVariant));
        mTitleView.setTextColor(mTheme.onSurface);
        mValueView.setTextColor(mTheme.onSurface);
        mSlider.applyTheme(mTheme);
        if (StateStore.OSD_TYPE_VOLUME.equals(mCurrentType)) {
            updateVolumeIconAndTitle(mCurrentMuted, mCurrentValue, null);
        } else {
            mIconButton.setBackground(M3Theme.shape(mTheme.primaryContainer, dp(mWindowCtx, 999), 0, 0));
            mIconView.setIcon(OsdIconView.ICON_BRIGHTNESS, mTheme.onPrimaryContainer);
            boolean isDdc = StateStore.BACKEND_DDC.equals(mCurrentBackend);
            int chipBg = isDdc ? mTheme.tertiaryContainer : mTheme.secondaryContainer;
            int chipFg = isDdc ? mTheme.onTertiaryContainer : mTheme.onSecondaryContainer;
            mBackendChip.setBackground(M3Theme.shape(chipBg, dp(mWindowCtx, 999), 0, 0));
            mBackendChip.setTextColor(chipFg);
        }
    }

    private void bindBrightness(
            StateStore.DisplayState st,
            int value,
            boolean hasValue,
            String target,
            String label,
            String backend,
            boolean animateSlider) {
        boolean isInternal = StateStore.OSD_TARGET_INTERNAL.equals(target);
        mCurrentTarget = isInternal ? StateStore.OSD_TARGET_INTERNAL : StateStore.OSD_TARGET_EXTERNAL;
        mCurrentMuted = false;

        int clamped = StateStore.clampBrightness(hasValue ? value : st.extBrightness);
        String effBackend = (backend != null && !backend.isEmpty())
                ? StateStore.normalizeBackend(backend)
                : st.extBrightnessBackend;
        mCurrentBackend = effBackend;
        mCurrentValue = clamped;
        String effLabel;
        if (label != null && !label.isEmpty()) {
            effLabel = label;
        } else if (isInternal) {
            effLabel = "内置屏幕";
        } else {
            effLabel = StateStore.monitorDisplayName(st);
        }

        mIconButton.setClickable(false);
        mIconButton.setBackground(M3Theme.shape(mTheme.primaryContainer, dp(mWindowCtx, 999), 0, 0));
        mIconView.setIcon(OsdIconView.ICON_BRIGHTNESS, mTheme.onPrimaryContainer);
        mIconView.setLevel((clamped - StateStore.EXT_BRIGHTNESS_MIN) / 90f);

        mTitleView.setText(isInternal ? ("亮度 · " + effLabel) : ("外接亮度 · " + effLabel));
        if (isInternal) {
            mBackendChip.setVisibility(View.GONE);
        } else {
            mBackendChip.setVisibility(View.VISIBLE);
            mBackendChip.setText(StateStore.backendShortLabel(effBackend));
            boolean isDdc = StateStore.BACKEND_DDC.equals(effBackend);
            int chipBg = isDdc ? mTheme.tertiaryContainer : mTheme.secondaryContainer;
            int chipFg = isDdc ? mTheme.onTertiaryContainer : mTheme.onSecondaryContainer;
            mBackendChip.setBackground(M3Theme.shape(chipBg, dp(mWindowCtx, 999), 0, 0));
            mBackendChip.setTextColor(chipFg);
        }

        mSlider.setRange(StateStore.EXT_BRIGHTNESS_MIN, StateStore.EXT_BRIGHTNESS_MAX);
        mSlider.setStepSize(5);
        if (!mDragging) {
            mSlider.setValue(clamped, animateSlider);
            mValueView.setText(clamped + "%");
        }
    }

    private void bindVolume(
            int value,
            boolean hasValue,
            boolean muted,
            boolean hasMuted,
            String label,
            boolean animateSlider) {
        AudioManager am = mAppCtx.getSystemService(AudioManager.class);
        int maxVol = am != null ? Math.max(1, am.getStreamMaxVolume(AudioManager.STREAM_MUSIC)) : 15;
        int curVol = am != null ? am.getStreamVolume(AudioManager.STREAM_MUSIC) : 0;
        boolean sysMuted = am != null && am.isStreamMute(AudioManager.STREAM_MUSIC);
        if (curVol > 0) {
            mLastNonZeroVolIndex = curVol;
        }

        int pct = hasValue
                ? Math.max(0, Math.min(100, value))
                : Math.round(curVol * 100f / maxVol);
        boolean effMuted = hasMuted ? muted : (sysMuted || pct == 0);
        mCurrentMuted = effMuted;
        mCurrentValue = pct;

        mIconButton.setClickable(true);
        updateVolumeIconAndTitle(effMuted, pct, label);
        mBackendChip.setVisibility(View.GONE);

        mSlider.setRange(0, 100);
        mSlider.setStepSize(5);
        if (!mDragging) {
            mSlider.setValue(effMuted ? 0 : pct, animateSlider);
            mValueView.setText(effMuted ? "静音" : (pct + "%"));
        }
    }

    private void updateVolumeIconAndTitle(boolean muted, int pct, String customLabel) {
        int btnBg = muted ? mTheme.surfaceContainerHighest : mTheme.primaryContainer;
        int iconFg = muted ? mTheme.onSurfaceVariant : mTheme.onPrimaryContainer;
        mIconButton.setBackground(M3Theme.rippleShape(
                btnBg, mTheme.rippleColorOn(iconFg), dp(mWindowCtx, 999), 0, 0));

        int iconType;
        if (muted || pct <= 0) {
            iconType = OsdIconView.ICON_VOLUME_MUTE;
        } else if (pct < 50) {
            iconType = OsdIconView.ICON_VOLUME_LOW;
        } else {
            iconType = OsdIconView.ICON_VOLUME_HIGH;
        }
        mIconView.setIcon(iconType, iconFg);
        mTitleView.setText(muted ? "媒体音量 · 已静音" : "媒体音量");
    }

    private void onIconClicked() {
        if (!StateStore.OSD_TYPE_VOLUME.equals(mCurrentType)) return;
        cancelAutoDismiss();
        AudioManager am = mAppCtx.getSystemService(AudioManager.class);
        if (am != null) {
            try {
                int maxVol = Math.max(1, am.getStreamMaxVolume(AudioManager.STREAM_MUSIC));
                int curBefore = am.getStreamVolume(AudioManager.STREAM_MUSIC);
                boolean wasMuted = am.isStreamMute(AudioManager.STREAM_MUSIC) || curBefore == 0;
                // Strictly flags=0 so Android system VolumeDialog never appears
                if (wasMuted) {
                    am.adjustStreamVolume(
                            AudioManager.STREAM_MUSIC, AudioManager.ADJUST_UNMUTE, 0);
                    if (am.getStreamVolume(AudioManager.STREAM_MUSIC) == 0) {
                        int restoreIdx = mLastNonZeroVolIndex > 0
                                ? Math.min(maxVol, mLastNonZeroVolIndex)
                                : Math.max(1, Math.round(maxVol * 0.30f));
                        am.setStreamVolume(AudioManager.STREAM_MUSIC, restoreIdx, 0);
                    }
                } else {
                    if (curBefore > 0) {
                        mLastNonZeroVolIndex = curBefore;
                    }
                    am.adjustStreamVolume(
                            AudioManager.STREAM_MUSIC, AudioManager.ADJUST_MUTE, 0);
                }
                int curVol = am.getStreamVolume(AudioManager.STREAM_MUSIC);
                boolean muted = am.isStreamMute(AudioManager.STREAM_MUSIC) || curVol == 0;
                int pct = Math.round(curVol * 100f / maxVol);
                mCurrentMuted = muted;
                mCurrentValue = pct;
                updateVolumeIconAndTitle(muted, pct, null);
                mSlider.setValue(muted ? 0 : pct, true);
                mValueView.setText(muted ? "静音" : (pct + "%"));
            } catch (Exception e) {
                Log.w(TAG, "Volume mute toggle failed", e);
            }
        }
        if (!mHovering && !mDragging) {
            scheduleAutoDismiss(AUTO_DISMISS_MS);
        }
    }

    private void onSliderDragged(int value, boolean isFinal) {
        if (StateStore.OSD_TYPE_VOLUME.equals(mCurrentType)) {
            int pct = Math.max(0, Math.min(100, value));
            boolean muted = (pct == 0);
            mCurrentMuted = muted;
            mCurrentValue = pct;
            updateVolumeIconAndTitle(muted, pct, null);
            mValueView.setText(muted ? "静音" : (pct + "%"));

            AudioManager am = mAppCtx.getSystemService(AudioManager.class);
            if (am != null) {
                try {
                    int maxVol = Math.max(1, am.getStreamMaxVolume(AudioManager.STREAM_MUSIC));
                    int idx = Math.round(pct * maxVol / 100f);
                    if (idx > 0) {
                        mLastNonZeroVolIndex = idx;
                    }
                    if (isFinal || idx != mLastStreamedVolIndex) {
                        mLastStreamedVolIndex = idx;
                        if (idx > 0 && am.isStreamMute(AudioManager.STREAM_MUSIC)) {
                            am.adjustStreamVolume(
                                    AudioManager.STREAM_MUSIC, AudioManager.ADJUST_UNMUTE, 0);
                        }
                        // Strictly flags=0 so Android's built-in VolumeDialog never overlaps
                        am.setStreamVolume(AudioManager.STREAM_MUSIC, idx, 0);
                    }
                } catch (Exception e) {
                    Log.w(TAG, "setStreamVolume failed", e);
                }
            }
        } else {
            int clamped = StateStore.clampBrightness(value);
            mCurrentValue = clamped;
            mValueView.setText(clamped + "%");
            mIconView.setLevel((clamped - StateStore.EXT_BRIGHTNESS_MIN) / 90f);
            mBrightnessThrottle.stream(mCurrentTarget, clamped, isFinal);
        }
    }

    private void animateIn() {
        if (mCapsule == null || mWindowCtx == null) return;
        mCapsule.animate().setListener(null).cancel();
        mCapsule.setAlpha(0f);
        mCapsule.setTranslationY(dp(mWindowCtx, 14));
        mCapsule.animate()
                .alpha(1f)
                .translationY(0f)
                .setDuration(150L)
                .setInterpolator(new DecelerateInterpolator())
                .start();
    }

    private void scheduleAutoDismiss(long delayMs) {
        mMainHandler.removeCallbacks(mAutoDismissRunnable);
        if (!mHovering && !mDragging) {
            mMainHandler.postDelayed(mAutoDismissRunnable, delayMs);
        }
    }

    private void cancelAutoDismiss() {
        mMainHandler.removeCallbacks(mAutoDismissRunnable);
    }

    private void dismissAnimated() {
        if (mOverlayRoot == null || mCapsule == null || mWindowCtx == null) return;
        if (mHovering || mDragging) return;
        mDismissing = true;
        mCapsule.animate().setListener(null).cancel();
        mCapsule.animate()
                .alpha(0f)
                .translationY(dp(mWindowCtx, 10))
                .setDuration(180L)
                .setInterpolator(new AccelerateInterpolator())
                .setListener(new AnimatorListenerAdapter() {
                    @Override
                    public void onAnimationEnd(Animator animation) {
                        if (mDismissing) {
                            removeWindowImmediate();
                        }
                    }
                })
                .start();
    }

    private void removeWindowImmediate() {
        mMainHandler.removeCallbacks(mAutoDismissRunnable);
        mBrightnessThrottle.reset();
        mDismissing = false;
        mHovering = false;
        mDragging = false;
        if (mCapsule != null) {
            mCapsule.animate().setListener(null).cancel();
        }
        if (mWindowManager != null && mOverlayRoot != null) {
            try {
                mWindowManager.removeViewImmediate(mOverlayRoot);
            } catch (Exception ignored) {
            }
        }
        mOverlayRoot = null;
        mCapsule = null;
        mIconButton = null;
        mIconView = null;
        mTitleView = null;
        mBackendChip = null;
        mSlider = null;
        mValueView = null;
        mWindowManager = null;
        mWindowCtx = null;
        mAttachedDisplayId = Display.INVALID_DISPLAY;
        mAttachedNightMode = -1;
    }

    private static int dp(Context ctx, float v) {
        return M3Theme.dp(ctx, v);
    }
}
