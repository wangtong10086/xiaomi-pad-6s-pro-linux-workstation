package com.xiaomi.sheng.extdisplay;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.util.TypedValue;
import android.view.View;

/**
 * Resolution-independent Material Design 3 vector glyph view for Brightness, Volume,
 * and Display selector icons (crisp at all DPIs and Monet light/dark themes).
 */
public class OsdIconView extends View {
    public static final int ICON_BRIGHTNESS = 1;
    public static final int ICON_VOLUME_HIGH = 2;
    public static final int ICON_VOLUME_LOW = 3;
    public static final int ICON_VOLUME_MUTE = 4;
    public static final int ICON_TABLET = 5;
    public static final int ICON_MONITOR = 6;
    public static final int ICON_DESKTOP_WINDOW = 7;

    private int mIconType = ICON_BRIGHTNESS;
    private int mColor = 0xFFFFFFFF;
    private float mLevel = 1.0f; // 0..1 subtle visual scale for brightness rays

    private final Paint mStrokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mFillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF mRect = new RectF();
    private final Path mPath = new Path();

    public OsdIconView(Context context) {
        super(context);
        mStrokePaint.setStyle(Paint.Style.STROKE);
        mStrokePaint.setStrokeCap(Paint.Cap.ROUND);
        mStrokePaint.setStrokeJoin(Paint.Join.ROUND);
        mFillPaint.setStyle(Paint.Style.FILL);
    }

    public OsdIconView(Context context, int iconType) {
        this(context);
        mIconType = iconType;
    }

    public void setIcon(int iconType, int color) {
        mIconType = iconType;
        mColor = color;
        invalidate();
    }

    public void setColor(int color) {
        mColor = color;
        invalidate();
    }

    public void setLevel(float level) {
        float clamped = Math.max(0f, Math.min(1f, level));
        if (Math.abs(clamped - mLevel) > 0.01f) {
            mLevel = clamped;
            invalidate();
        }
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float w = getWidth();
        float h = getHeight();
        if (w <= 0 || h <= 0) return;

        float s = Math.min(w, h);
        float cx = w * 0.5f;
        float cy = h * 0.5f;
        float sw = Math.max(dp(1.6f), s * 0.085f);
        mStrokePaint.setStrokeWidth(sw);
        mStrokePaint.setColor(mColor);
        mFillPaint.setColor(mColor);

        switch (mIconType) {
            case ICON_BRIGHTNESS:
                drawSun(canvas, cx, cy, s);
                break;
            case ICON_VOLUME_HIGH:
                drawSpeaker(canvas, cx, cy, s, 2, false);
                break;
            case ICON_VOLUME_LOW:
                drawSpeaker(canvas, cx, cy, s, 1, false);
                break;
            case ICON_VOLUME_MUTE:
                drawSpeaker(canvas, cx, cy, s, 0, true);
                break;
            case ICON_TABLET:
                drawTablet(canvas, cx, cy, s);
                break;
            case ICON_MONITOR:
                drawMonitor(canvas, cx, cy, s);
                break;
            case ICON_DESKTOP_WINDOW:
                drawDesktopWindow(canvas, cx, cy, s);
                break;
            default:
                break;
        }
    }

    private void drawSun(Canvas canvas, float cx, float cy, float s) {
        float coreR = s * 0.19f;
        canvas.drawCircle(cx, cy, coreR, mStrokePaint);
        // Subtle inner filled center dot when bright
        if (mLevel > 0.25f) {
            canvas.drawCircle(cx, cy, coreR * (0.35f + 0.35f * mLevel), mFillPaint);
        }
        float innerRay = s * 0.30f;
        float outerRay = s * (0.37f + 0.06f * mLevel);
        for (int i = 0; i < 8; i++) {
            double rad = Math.toRadians(i * 45.0);
            float cos = (float) Math.cos(rad);
            float sin = (float) Math.sin(rad);
            canvas.drawLine(
                    cx + cos * innerRay, cy + sin * innerRay,
                    cx + cos * outerRay, cy + sin * outerRay,
                    mStrokePaint);
        }
    }

    private void drawSpeaker(Canvas canvas, float cx, float cy, float s, int waves, boolean muted) {
        float left = cx - s * 0.34f;
        float boxRight = cx - s * 0.15f;
        float coneRight = cx + s * 0.03f;
        float boxHalfH = s * 0.14f;
        float coneHalfH = s * 0.29f;

        mPath.reset();
        mPath.moveTo(left, cy - boxHalfH);
        mPath.lineTo(boxRight, cy - boxHalfH);
        mPath.lineTo(coneRight, cy - coneHalfH);
        mPath.lineTo(coneRight, cy + coneHalfH);
        mPath.lineTo(boxRight, cy + boxHalfH);
        mPath.lineTo(left, cy + boxHalfH);
        mPath.close();
        canvas.drawPath(mPath, mStrokePaint);

        if (muted) {
            float x1 = cx + s * 0.14f;
            float x2 = cx + s * 0.35f;
            float y1 = cy - s * 0.11f;
            float y2 = cy + s * 0.11f;
            canvas.drawLine(x1, y1, x2, y2, mStrokePaint);
            canvas.drawLine(x2, y1, x1, y2, mStrokePaint);
        } else {
            if (waves >= 1) {
                float r1 = s * 0.18f;
                mRect.set(coneRight - r1 * 0.45f, cy - r1, coneRight + r1 * 1.1f, cy + r1);
                canvas.drawArc(mRect, -48f, 96f, false, mStrokePaint);
            }
            if (waves >= 2) {
                float r2 = s * 0.32f;
                mRect.set(coneRight - r2 * 0.55f, cy - r2, coneRight + r2 * 1.05f, cy + r2);
                canvas.drawArc(mRect, -50f, 100f, false, mStrokePaint);
            }
        }
    }

    private void drawTablet(Canvas canvas, float cx, float cy, float s) {
        float rw = s * 0.72f;
        float rh = s * 0.52f;
        float r = dp(2.5f);
        mRect.set(cx - rw * 0.5f, cy - rh * 0.5f, cx + rw * 0.5f, cy + rh * 0.5f);
        canvas.drawRoundRect(mRect, r, r, mStrokePaint);
        // Subtle pill navigation handle at bottom inside tablet
        float barW = rw * 0.28f;
        canvas.drawLine(cx - barW * 0.5f, mRect.bottom - dp(2.8f),
                cx + barW * 0.5f, mRect.bottom - dp(2.8f), mStrokePaint);
    }

    private void drawMonitor(Canvas canvas, float cx, float cy, float s) {
        float rw = s * 0.78f;
        float rh = s * 0.50f;
        float r = dp(2.5f);
        float top = cy - rh * 0.58f;
        mRect.set(cx - rw * 0.5f, top, cx + rw * 0.5f, top + rh);
        canvas.drawRoundRect(mRect, r, r, mStrokePaint);
        float neckBottom = mRect.bottom + s * 0.14f;
        canvas.drawLine(cx, mRect.bottom, cx, neckBottom, mStrokePaint);
        float baseW = rw * 0.46f;
        canvas.drawLine(cx - baseW * 0.5f, neckBottom, cx + baseW * 0.5f, neckBottom, mStrokePaint);
    }

    private void drawDesktopWindow(Canvas canvas, float cx, float cy, float s) {
        float r = dp(2.2f);
        // Back window (top-left)
        float bw = s * 0.54f;
        float bh = s * 0.44f;
        float bx = cx - s * 0.36f;
        float by = cy - s * 0.34f;
        mRect.set(bx, by, bx + bw, by + bh);
        canvas.drawRoundRect(mRect, r, r, mStrokePaint);
        canvas.drawLine(bx, by + bh * 0.28f, bx + bw, by + bh * 0.28f, mStrokePaint);

        // Front window (bottom-right)
        float fw = s * 0.56f;
        float fh = s * 0.46f;
        float fx = cx - s * 0.18f;
        float fy = cy - s * 0.12f;
        mRect.set(fx, fy, fx + fw, fy + fh);
        canvas.drawRoundRect(mRect, r, r, mStrokePaint);
        canvas.drawLine(fx, fy + fh * 0.28f, fx + fw, fy + fh * 0.28f, mStrokePaint);
    }

    private float dp(float v) {
        return TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }
}
