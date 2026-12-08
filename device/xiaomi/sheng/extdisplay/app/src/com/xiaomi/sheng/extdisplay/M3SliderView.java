package com.xiaomi.sheng.extdisplay;

import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewParent;
import android.view.animation.DecelerateInterpolator;

/**
 * Android 16 Material Design 3 Expressive Slider.
 * Features thick pill active/inactive tracks with asymmetric inner corners,
 * vertical rounded handle with track gap, end-stop indicator dot, smooth external
 * value transitions, touch/mouse drag, hover feedback, and mouse-wheel stepping.
 */
public class M3SliderView extends View {
    public interface OnValueChangeListener {
        void onValueChanged(int value, boolean fromUser);

        default void onStartTrackingTouch(int value) {}

        default void onStopTrackingTouch(int value) {}
    }

    public interface OnHoverStateListener {
        void onHoverStateChanged(boolean hovered);
    }

    private int mMin = 0;
    private int mMax = 100;
    private int mValue = 100;
    private float mDisplayValue = 100f;
    private int mStepSize = 5;

    private boolean mDragging = false;
    private boolean mHovered = false;
    private boolean mCompact = false;

    private int mActiveColor;
    private int mInactiveColor;
    private int mHandleColor;
    private int mStopDotColor;
    private int mHaloColor;
    private int mDisabledActiveColor;
    private int mDisabledInactiveColor;

    private final Paint mPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF mRect = new RectF();
    private final Path mPath = new Path();
    private final float[] mRadii = new float[8];

    private ValueAnimator mAnimator;
    private OnValueChangeListener mListener;
    private OnHoverStateListener mHoverListener;

    public M3SliderView(Context context) {
        super(context);
        setClickable(true);
        setFocusable(true);
        mPaint.setStyle(Paint.Style.FILL);
        applyTheme(new M3Theme(context));
    }

    public void setCompact(boolean compact) {
        if (mCompact != compact) {
            mCompact = compact;
            requestLayout();
            invalidate();
        }
    }

    public void applyTheme(M3Theme theme) {
        mActiveColor = theme.primary;
        mInactiveColor = M3Theme.withAlpha(theme.primary, theme.dark ? 54 : 44);
        mHandleColor = theme.primary;
        mStopDotColor = M3Theme.withAlpha(theme.primary, theme.dark ? 165 : 150);
        mHaloColor = M3Theme.withAlpha(theme.primary, theme.dark ? 42 : 30);
        mDisabledActiveColor = M3Theme.withAlpha(theme.onSurface, 88);
        mDisabledInactiveColor = M3Theme.withAlpha(theme.onSurface, 34);
        invalidate();
    }

    public void setRange(int min, int max) {
        if (max <= min) max = min + 1;
        mMin = min;
        mMax = max;
        mValue = clamp(mValue);
        mDisplayValue = mValue;
        invalidate();
    }

    public void setStepSize(int step) {
        mStepSize = Math.max(1, step);
    }

    public int getValue() {
        return mValue;
    }

    public boolean isDragging() {
        return mDragging;
    }

    public void setValue(int value, boolean animate) {
        int clamped = clamp(value);
        if (mDragging) return;
        mValue = clamped;
        cancelAnimator();
        if (animate && Math.abs(mDisplayValue - clamped) > 0.25f) {
            mAnimator = ValueAnimator.ofFloat(mDisplayValue, clamped);
            mAnimator.setDuration(90L);
            mAnimator.setInterpolator(new DecelerateInterpolator());
            mAnimator.addUpdateListener(a -> {
                mDisplayValue = (float) a.getAnimatedValue();
                invalidate();
            });
            mAnimator.start();
        } else {
            mDisplayValue = clamped;
            invalidate();
        }
    }

    public void setOnValueChangeListener(OnValueChangeListener listener) {
        mListener = listener;
    }

    public void setOnHoverStateListener(OnHoverStateListener listener) {
        mHoverListener = listener;
    }

    private void cancelAnimator() {
        if (mAnimator != null) {
            mAnimator.cancel();
            mAnimator = null;
        }
    }

    private int clamp(int v) {
        return Math.max(mMin, Math.min(mMax, v));
    }

    @Override
    protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
        int desiredH = M3Theme.dp(getContext(), mCompact ? 32 : 38);
        int w = resolveSize(M3Theme.dp(getContext(), 220), widthMeasureSpec);
        int h = resolveSize(desiredH, heightMeasureSpec);
        setMeasuredDimension(w, h);
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float w = getWidth();
        float h = getHeight();
        if (w <= 0 || h <= 0) return;

        float padH = M3Theme.dp(getContext(), 6);
        float trackLeft = padH;
        float trackRight = w - padH;
        float trackSpan = Math.max(1f, trackRight - trackLeft);

        float trackH = M3Theme.dp(getContext(), mCompact ? 12 : 16);
        float outerR = trackH * 0.5f;
        float innerR = M3Theme.dp(getContext(), 2.5f);
        float cy = h * 0.5f;
        float trackTop = cy - trackH * 0.5f;
        float trackBottom = cy + trackH * 0.5f;

        float handleW = M3Theme.dp(getContext(), (mDragging || mHovered) ? 5f : 4f);
        float handleH = M3Theme.dp(getContext(), mCompact ? (mDragging ? 26 : 24) : (mDragging ? 32 : 28));
        float gap = M3Theme.dp(getContext(), 5.5f);

        float frac = (mDisplayValue - mMin) / (float) Math.max(1, mMax - mMin);
        frac = Math.max(0f, Math.min(1f, frac));
        float thumbX = trackLeft + frac * trackSpan;

        boolean enabled = isEnabled();
        int activeColor = enabled ? mActiveColor : mDisabledActiveColor;
        int inactiveColor = enabled ? mInactiveColor : mDisabledInactiveColor;
        int handleColor = enabled ? mHandleColor : mDisabledActiveColor;

        // 1. Active track (left of handle)
        float activeRight = thumbX - handleW * 0.5f - gap;
        if (activeRight > trackLeft + innerR) {
            mRect.set(trackLeft, trackTop, activeRight, trackBottom);
            float effOuterR = Math.min(outerR, mRect.width() * 0.5f);
            float effInnerR = Math.min(innerR, mRect.width() * 0.5f);
            setRadii(effOuterR, effInnerR, effInnerR, effOuterR);
            mPath.reset();
            mPath.addRoundRect(mRect, mRadii, Path.Direction.CW);
            mPaint.setColor(activeColor);
            canvas.drawPath(mPath, mPaint);
        }

        // 2. Inactive track (right of handle)
        float inactiveLeft = thumbX + handleW * 0.5f + gap;
        if (trackRight > inactiveLeft + innerR) {
            mRect.set(inactiveLeft, trackTop, trackRight, trackBottom);
            float effOuterR = Math.min(outerR, mRect.width() * 0.5f);
            float effInnerR = Math.min(innerR, mRect.width() * 0.5f);
            setRadii(effInnerR, effOuterR, effOuterR, effInnerR);
            mPath.reset();
            mPath.addRoundRect(mRect, mRadii, Path.Direction.CW);
            mPaint.setColor(inactiveColor);
            canvas.drawPath(mPath, mPaint);

            // M3 expressive end-stop dot inside trailing edge of inactive track
            if (enabled && mRect.width() > M3Theme.dp(getContext(), 12)) {
                float dotR = M3Theme.dp(getContext(), 2f);
                float dotX = trackRight - trackH * 0.5f;
                if (dotX - dotR > inactiveLeft + M3Theme.dp(getContext(), 2)) {
                    mPaint.setColor(mStopDotColor);
                    canvas.drawCircle(dotX, cy, dotR, mPaint);
                }
            }
        }

        // 3. Soft halo behind handle on hover/drag
        if (enabled && (mDragging || mHovered)) {
            float haloW = handleW + M3Theme.dp(getContext(), 8);
            float haloH = handleH + M3Theme.dp(getContext(), 6);
            mRect.set(thumbX - haloW * 0.5f, cy - haloH * 0.5f,
                    thumbX + haloW * 0.5f, cy + haloH * 0.5f);
            mPaint.setColor(mHaloColor);
            canvas.drawRoundRect(mRect, haloW * 0.5f, haloW * 0.5f, mPaint);
        }

        // 4. Vertical M3 pill handle
        mRect.set(thumbX - handleW * 0.5f, cy - handleH * 0.5f,
                thumbX + handleW * 0.5f, cy + handleH * 0.5f);
        mPaint.setColor(handleColor);
        canvas.drawRoundRect(mRect, handleW * 0.5f, handleW * 0.5f, mPaint);
    }

    private void setRadii(float tl, float tr, float br, float bl) {
        mRadii[0] = tl;
        mRadii[1] = tl;
        mRadii[2] = tr;
        mRadii[3] = tr;
        mRadii[4] = br;
        mRadii[5] = br;
        mRadii[6] = bl;
        mRadii[7] = bl;
    }

    private int valueFromX(float x) {
        float padH = M3Theme.dp(getContext(), 6);
        float trackLeft = padH;
        float trackRight = getWidth() - padH;
        float span = Math.max(1f, trackRight - trackLeft);
        float frac = (x - trackLeft) / span;
        frac = Math.max(0f, Math.min(1f, frac));
        return clamp(Math.round(mMin + frac * (mMax - mMin)));
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (!isEnabled()) return false;
        int action = event.getActionMasked();
        switch (action) {
            case MotionEvent.ACTION_DOWN: {
                cancelAnimator();
                ViewParent parent = getParent();
                if (parent != null) {
                    parent.requestDisallowInterceptTouchEvent(true);
                }
                mDragging = true;
                int v = valueFromX(event.getX());
                boolean changed = (v != mValue);
                mValue = v;
                mDisplayValue = v;
                invalidate();
                if (mListener != null) {
                    mListener.onStartTrackingTouch(mValue);
                    if (changed) {
                        mListener.onValueChanged(mValue, true);
                    } else {
                        // Also emit on tap at same spot to confirm interactive responsiveness
                        mListener.onValueChanged(mValue, true);
                    }
                }
                return true;
            }
            case MotionEvent.ACTION_MOVE: {
                if (!mDragging) return false;
                int v = valueFromX(event.getX());
                if (v != mValue) {
                    mValue = v;
                    mDisplayValue = v;
                    invalidate();
                    if (mListener != null) {
                        mListener.onValueChanged(mValue, true);
                    }
                }
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL: {
                if (!mDragging) return false;
                int v = valueFromX(event.getX());
                boolean changed = (v != mValue);
                mValue = v;
                mDisplayValue = v;
                mDragging = false;
                ViewParent parent = getParent();
                if (parent != null) {
                    parent.requestDisallowInterceptTouchEvent(false);
                }
                invalidate();
                if (mListener != null) {
                    if (changed) {
                        mListener.onValueChanged(mValue, true);
                    }
                    mListener.onStopTrackingTouch(mValue);
                }
                return true;
            }
            default:
                return super.onTouchEvent(event);
        }
    }

    @Override
    public boolean onHoverEvent(MotionEvent event) {
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_HOVER_ENTER || action == MotionEvent.ACTION_HOVER_MOVE) {
            if (!mHovered) {
                mHovered = true;
                invalidate();
                if (mHoverListener != null) mHoverListener.onHoverStateChanged(true);
            }
            return true;
        } else if (action == MotionEvent.ACTION_HOVER_EXIT) {
            if (mHovered) {
                mHovered = false;
                invalidate();
                if (mHoverListener != null) mHoverListener.onHoverStateChanged(false);
            }
            return true;
        }
        return super.onHoverEvent(event);
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent event) {
        if (!isEnabled()) return false;
        if (event.getActionMasked() == MotionEvent.ACTION_SCROLL) {
            float vscroll = event.getAxisValue(MotionEvent.AXIS_VSCROLL);
            if (vscroll != 0f) {
                int delta = vscroll > 0f ? mStepSize : -mStepSize;
                stepBy(delta);
                return true;
            }
        }
        return super.onGenericMotionEvent(event);
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        if (!isEnabled()) return super.onKeyDown(keyCode, event);
        if (keyCode == KeyEvent.KEYCODE_DPAD_LEFT) {
            stepBy(-mStepSize);
            return true;
        }
        if (keyCode == KeyEvent.KEYCODE_DPAD_RIGHT) {
            stepBy(+mStepSize);
            return true;
        }
        return super.onKeyDown(keyCode, event);
    }

    private void stepBy(int delta) {
        int next = clamp(mValue + delta);
        if (next == mValue) return;
        cancelAnimator();
        mValue = next;
        mDisplayValue = next;
        invalidate();
        if (mListener != null) {
            mListener.onStartTrackingTouch(mValue);
            mListener.onValueChanged(mValue, true);
            mListener.onStopTrackingTouch(mValue);
        }
    }

    @Override
    protected void onDetachedFromWindow() {
        super.onDetachedFromWindow();
        cancelAnimator();
    }
}
