package com.xiaomi.sheng.extdisplay;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.util.TypedValue;
import android.view.View;

public class ModeIconView extends View {
    private final String mMode;
    private int mActiveColor;
    private int mMutedColor;
    private int mFillColor;
    private int mOccludeBgColor;

    private final Paint mStrokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mFillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF mRect = new RectF();

    public ModeIconView(Context context, String mode) {
        super(context);
        mMode = mode;
        mStrokePaint.setStyle(Paint.Style.STROKE);
        mStrokePaint.setStrokeCap(Paint.Cap.ROUND);
        mStrokePaint.setStrokeJoin(Paint.Join.ROUND);
        mFillPaint.setStyle(Paint.Style.FILL);
    }

    public void setColors(int activeColor, int mutedColor, int fillColor, int occludeBgColor) {
        mActiveColor = activeColor;
        mMutedColor = mutedColor;
        mFillColor = fillColor;
        mOccludeBgColor = occludeBgColor;
        invalidate();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float w = getWidth();
        float h = getHeight();
        if (w <= 0 || h <= 0) return;

        float sw = dp(1.75f);
        float r = dp(2.75f);
        mStrokePaint.setStrokeWidth(sw);

        if (StateStore.MODE_MIRROR.equals(mMode)) {
            // Twin overlapping displays (Duplicate / Mirror) with clean front occlusion
            float bw = w * 0.54f;
            float bh = h * 0.56f;
            float x1 = w * 0.08f;
            float y1 = h * 0.14f;
            float x2 = w * 0.36f;
            float y2 = h * 0.30f;

            drawScreen(canvas, x1, y1, bw, bh, r, false, false, false);
            drawScreen(canvas, x2, y2, bw, bh, r, true, true, true);
            mStrokePaint.setColor(mActiveColor);
            float lx = x2 + bw * 0.28f;
            float rx = x2 + bw * 0.72f;
            canvas.drawLine(lx, y2 + bh * 0.40f, rx, y2 + bh * 0.40f, mStrokePaint);
            canvas.drawLine(lx, y2 + bh * 0.62f, rx, y2 + bh * 0.62f, mStrokePaint);
        } else if (StateStore.MODE_EXTEND.equals(mMode)) {
            // Tablet on left + wider external monitor on right
            float tw = w * 0.34f;
            float th = h * 0.54f;
            float tx = w * 0.06f;
            float ty = h * 0.28f;

            float mw = w * 0.48f;
            float mh = h * 0.62f;
            float mx = w * 0.46f;
            float my = h * 0.14f;

            drawScreen(canvas, tx, ty, tw, th, r, true, true, false);
            drawScreen(canvas, mx, my, mw, mh, r, true, true, false);
            drawStand(canvas, mx + mw * 0.5f, my + mh, mw * 0.42f, h * 0.11f, mActiveColor);
        } else if (StateStore.MODE_EXTERNAL_ONLY.equals(mMode)) {
            // Dimmed tablet on left + highlighted monitor on right
            float tw = w * 0.32f;
            float th = h * 0.50f;
            float tx = w * 0.06f;
            float ty = h * 0.30f;

            float mw = w * 0.50f;
            float mh = h * 0.64f;
            float mx = w * 0.44f;
            float my = h * 0.12f;

            drawScreen(canvas, tx, ty, tw, th, r, false, false, false);
            drawScreen(canvas, mx, my, mw, mh, r, true, true, false);
            drawStand(canvas, mx + mw * 0.5f, my + mh, mw * 0.44f, h * 0.11f, mActiveColor);
        } else {
            // MODE_DISABLED: highlighted tablet on left + dimmed slashed monitor on right
            float tw = w * 0.36f;
            float th = h * 0.56f;
            float tx = w * 0.06f;
            float ty = h * 0.24f;

            float mw = w * 0.46f;
            float mh = h * 0.56f;
            float mx = w * 0.48f;
            float my = h * 0.18f;

            drawScreen(canvas, tx, ty, tw, th, r, true, true, false);
            drawScreen(canvas, mx, my, mw, mh, r, false, false, false);
            drawStand(canvas, mx + mw * 0.5f, my + mh, mw * 0.38f, h * 0.10f, mMutedColor);
            mStrokePaint.setColor(mMutedColor);
            canvas.drawLine(mx + dp(2), my + mh - dp(2), mx + mw - dp(2), my + dp(2), mStrokePaint);
        }
    }

    private void drawScreen(
            Canvas canvas, float x, float y, float w, float h, float r,
            boolean active, boolean filled, boolean occlude) {
        mRect.set(x, y, x + w, y + h);
        if (occlude && mOccludeBgColor != 0) {
            mFillPaint.setColor(mOccludeBgColor);
            canvas.drawRoundRect(mRect, r, r, mFillPaint);
        }
        if (filled) {
            mFillPaint.setColor(mFillColor);
            canvas.drawRoundRect(mRect, r, r, mFillPaint);
        }
        mStrokePaint.setColor(active ? mActiveColor : mMutedColor);
        canvas.drawRoundRect(mRect, r, r, mStrokePaint);
    }

    private void drawStand(Canvas canvas, float cx, float topY, float baseW, float h, int color) {
        mStrokePaint.setColor(color);
        canvas.drawLine(cx, topY, cx, topY + h, mStrokePaint);
        canvas.drawLine(cx - baseW * 0.5f, topY + h, cx + baseW * 0.5f, topY + h, mStrokePaint);
    }

    private float dp(float v) {
        return TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }
}
