package com.xiaomi.sheng.extdisplay;

import android.content.Context;
import android.content.res.ColorStateList;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.util.TypedValue;

/**
 * Android 14+/16 Material Design 3 (Material You / Monet Dynamic Color) token resolver.
 * Strictly reads system dynamic color tokens (android.R.color.system_*) so UI automatically
 * harmonizes with wallpaper accent and system Settings light/dark theme.
 */
public final class M3Theme {
    public final boolean dark;

    public final int surface;
    public final int surfaceContainerLow;
    public final int surfaceContainer;
    public final int surfaceContainerHigh;
    public final int surfaceContainerHighest;

    public final int primary;
    public final int onPrimary;
    public final int primaryContainer;
    public final int onPrimaryContainer;

    public final int secondaryContainer;
    public final int onSecondaryContainer;

    public final int tertiaryContainer;
    public final int onTertiaryContainer;

    public final int errorContainer;
    public final int onErrorContainer;

    public final int onSurface;
    public final int onSurfaceVariant;
    public final int outline;
    public final int outlineVariant;

    public M3Theme(Context ctx) {
        int uiMode = ctx.getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK;
        this.dark = (uiMode == Configuration.UI_MODE_NIGHT_YES);

        this.surface = c(ctx,
                android.R.color.system_surface_dark,
                android.R.color.system_surface_light);
        this.surfaceContainerLow = c(ctx,
                android.R.color.system_surface_container_low_dark,
                android.R.color.system_surface_container_low_light);
        this.surfaceContainer = c(ctx,
                android.R.color.system_surface_container_dark,
                android.R.color.system_surface_container_light);
        this.surfaceContainerHigh = c(ctx,
                android.R.color.system_surface_container_high_dark,
                android.R.color.system_surface_container_high_light);
        this.surfaceContainerHighest = c(ctx,
                android.R.color.system_surface_container_highest_dark,
                android.R.color.system_surface_container_highest_light);

        this.primary = c(ctx,
                android.R.color.system_primary_dark,
                android.R.color.system_primary_light);
        this.onPrimary = c(ctx,
                android.R.color.system_on_primary_dark,
                android.R.color.system_on_primary_light);
        this.primaryContainer = c(ctx,
                android.R.color.system_primary_container_dark,
                android.R.color.system_primary_container_light);
        this.onPrimaryContainer = c(ctx,
                android.R.color.system_on_primary_container_dark,
                android.R.color.system_on_primary_container_light);

        this.secondaryContainer = c(ctx,
                android.R.color.system_secondary_container_dark,
                android.R.color.system_secondary_container_light);
        this.onSecondaryContainer = c(ctx,
                android.R.color.system_on_secondary_container_dark,
                android.R.color.system_on_secondary_container_light);

        this.tertiaryContainer = c(ctx,
                android.R.color.system_tertiary_container_dark,
                android.R.color.system_tertiary_container_light);
        this.onTertiaryContainer = c(ctx,
                android.R.color.system_on_tertiary_container_dark,
                android.R.color.system_on_tertiary_container_light);

        this.errorContainer = c(ctx,
                android.R.color.system_error_container_dark,
                android.R.color.system_error_container_light);
        this.onErrorContainer = c(ctx,
                android.R.color.system_on_error_container_dark,
                android.R.color.system_on_error_container_light);

        this.onSurface = c(ctx,
                android.R.color.system_on_surface_dark,
                android.R.color.system_on_surface_light);
        this.onSurfaceVariant = c(ctx,
                android.R.color.system_on_surface_variant_dark,
                android.R.color.system_on_surface_variant_light);
        this.outline = c(ctx,
                android.R.color.system_outline_dark,
                android.R.color.system_outline_light);
        this.outlineVariant = c(ctx,
                android.R.color.system_outline_variant_dark,
                android.R.color.system_outline_variant_light);
    }

    private int c(Context ctx, int darkRes, int lightRes) {
        return ctx.getColor(dark ? darkRes : lightRes);
    }

    public int rippleColorOn(int contentColor) {
        return withAlpha(contentColor, dark ? 44 : 32);
    }

    public static int withAlpha(int color, int alpha) {
        return (color & 0x00FFFFFF) | ((alpha & 0xFF) << 24);
    }

    public static GradientDrawable shape(int fillColor, float radiusPx, int strokePx, int strokeColor) {
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(fillColor);
        gd.setCornerRadius(radiusPx);
        if (strokePx > 0) {
            gd.setStroke(strokePx, strokeColor);
        }
        return gd;
    }

    public static Drawable rippleShape(
            int fillColor, int rippleColor, float radiusPx, int strokePx, int strokeColor) {
        GradientDrawable content = shape(fillColor, radiusPx, strokePx, strokeColor);
        GradientDrawable mask = shape(Color.WHITE, radiusPx, 0, 0);
        return new RippleDrawable(ColorStateList.valueOf(rippleColor), content, mask);
    }

    public static int dp(Context ctx, float v) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, ctx.getResources().getDisplayMetrics()));
    }
}
