package com.xiaomi.sheng.extdisplay;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;

public class ExtDisplaySummaryProvider extends ContentProvider {
    public static final String AUTHORITY = "com.xiaomi.sheng.extdisplay.settings";
    public static final Uri SUMMARY_URI =
            Uri.parse("content://" + AUTHORITY + "/getDynamicSummary");
    private static final String METHOD_GET_DYNAMIC_SUMMARY = "getDynamicSummary";
    private static final String META_DATA_PREFERENCE_SUMMARY = "com.android.settings.summary";

    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public Bundle call(String method, String arg, Bundle extras) {
        if (METHOD_GET_DYNAMIC_SUMMARY.equals(method)) {
            Context ctx = getContext();
            if (ctx == null) return null;
            StateStore.DisplayState st = StateStore.readState(ctx);
            Bundle out = new Bundle();
            out.putString(META_DATA_PREFERENCE_SUMMARY, StateStore.formatSettingsSummary(st));
            return out;
        }
        return super.call(method, arg, extras);
    }

    public static void notifyChanged(Context ctx) {
        if (ctx == null) return;
        try {
            ctx.getContentResolver().notifyChange(SUMMARY_URI, null);
        } catch (Exception ignored) {
        }
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder) {
        return null;
    }

    @Override
    public String getType(Uri uri) {
        return null;
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        return null;
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        return 0;
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        return 0;
    }
}
