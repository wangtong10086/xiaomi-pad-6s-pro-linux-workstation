package com.xiaomi.sheng.extdisplay.helper;

import android.graphics.Rect;
import android.util.Log;
import android.view.SurfaceControl;

/**
 * Hardware-composited, zero-CPU SurfaceControl ColorLayer dim overlay for the external display.
 *
 * Uses a bufferless EffectLayer/ColorLayer on the external display's layerStack with
 * TrustedOverlay enabled and no InputWindowInfo so pointer/touch events pass through with zero
 * overhead and zero tapjacking interference. At 100% brightness the layer is hidden completely
 * so HWC carries zero extra layer cost.
 */
public final class DimOverlayEngine {
    private static final String TAG = "ShengExtDimEngine";
    private static final String LAYER_NAME = "ShengExtDimLayer";
    // Root-level Z above Display <ext> container (Z=0), below hardware cursor overlays.
    private static final int DIM_LAYER_Z = 0x3FFFFFFF;
    private static final float[] BLACK_RGB = new float[]{0f, 0f, 0f};

    private SurfaceControl mLayer;
    private int mLayerStack = -1;
    private int mWidth = 0;
    private int mHeight = 0;
    private int mLastBrightness = 100;
    private float mLastAlpha = 0f;
    private boolean mShown = false;

    /**
     * Perceptual gamma curve mapping user brightness [10..100] to dim-layer alpha [0.82..0.0].
     * Never permits 0% pure black screen.
     *   100% -> alpha 0.000 (hidden, 100% luminance)
     *    80% -> alpha 0.271 (~72.9% luminance)
     *    60% -> alpha 0.500 (~50.0% luminance)
     *    40% -> alpha 0.679 (~32.1% luminance)
     *    20% -> alpha 0.796 (~20.4% luminance)
     *    10% -> alpha 0.820 (~18.0% luminance)
     */
    public static float brightnessPercentToAlpha(int percent) {
        int clamped = Math.max(10, Math.min(100, percent));
        if (clamped >= 100) {
            return 0f;
        }
        double norm = (clamped - 10.0) / 90.0;
        double transmittance = 0.18 + 0.82 * Math.pow(norm, 1.6);
        float alpha = (float) (1.0 - transmittance);
        return Math.max(0f, Math.min(0.82f, alpha));
    }

    /**
     * Apply or update the dim layer for the external display.
     *
     * @param layerStack Logical layerStack of the external display (must be > 0; never dims D0).
     * @param width      Display width in pixels.
     * @param height     Display height in pixels.
     * @param percent    Brightness [10..100].
     */
    public synchronized boolean apply(int layerStack, int width, int height, int percent) {
        int clamped = Math.max(10, Math.min(100, percent));
        float alpha = brightnessPercentToAlpha(clamped);

        if (layerStack <= 0 || width <= 0 || height <= 0) {
            teardown();
            mLastBrightness = clamped;
            mLastAlpha = 0f;
            return false;
        }

        // At 100% brightness, hide the layer cleanly to eliminate any HWC layer cost.
        if (clamped >= 100 || alpha <= 0.001f) {
            mLastBrightness = 100;
            mLastAlpha = 0f;
            if (mLayer != null && mLayer.isValid()) {
                try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
                    tx.setAlpha(mLayer, 0f)
                            .hide(mLayer)
                            .apply();
                    mShown = false;
                } catch (Throwable t) {
                    Log.w(TAG, "Failed hiding dim layer", t);
                    teardown();
                }
            }
            return true;
        }

        try {
            boolean newlyCreated = false;
            if (mLayer == null || !mLayer.isValid()) {
                mLayer = new SurfaceControl.Builder()
                        .setName(LAYER_NAME)
                        .setColorLayer()
                        .setCallsite("ShengExtDisplayHelper")
                        .build();
                newlyCreated = true;
            }

            try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
                if (newlyCreated || mLayerStack != layerStack) {
                    tx.setLayerStack(mLayer, layerStack);
                    mLayerStack = layerStack;
                }
                if (newlyCreated || mWidth != width || mHeight != height) {
                    // Use generous crop covering exact display bounds; updates seamlessly on mode switch.
                    tx.setCrop(mLayer, new Rect(0, 0, width, height));
                    mWidth = width;
                    mHeight = height;
                }
                if (newlyCreated) {
                    tx.setColor(mLayer, BLACK_RGB)
                            .setLayer(mLayer, DIM_LAYER_Z)
                            .setTrustedOverlay(mLayer, true);
                }
                tx.setAlpha(mLayer, alpha);
                if (!mShown || newlyCreated) {
                    tx.show(mLayer);
                    mShown = true;
                }
                tx.apply();
            }

            mLastBrightness = clamped;
            mLastAlpha = alpha;
            return true;
        } catch (Throwable t) {
            Log.e(TAG, "Failed applying HWC dim layer (stack=" + layerStack
                    + " " + width + "x" + height + " pct=" + clamped + ")", t);
            teardown();
            return false;
        }
    }

    public synchronized void teardown() {
        if (mLayer != null) {
            try {
                if (mLayer.isValid()) {
                    try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
                        tx.hide(mLayer).remove(mLayer).apply();
                    }
                }
            } catch (Throwable t) {
                Log.w(TAG, "Error tearing down dim layer", t);
            }
            try {
                mLayer.release();
            } catch (Throwable ignored) {
            }
            mLayer = null;
        }
        mLayerStack = -1;
        mWidth = 0;
        mHeight = 0;
        mShown = false;
        mLastAlpha = 0f;
    }

    public synchronized boolean isActive() {
        return mLayer != null && mLayer.isValid() && mShown;
    }

    public synchronized float getCurrentAlpha() {
        return mShown ? mLastAlpha : 0f;
    }

    public synchronized int getCurrentLayerStack() {
        return mLayerStack;
    }

    public synchronized int getLastBrightness() {
        return mLastBrightness;
    }
}
