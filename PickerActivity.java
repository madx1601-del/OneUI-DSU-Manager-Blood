package com.oneui.dsumanager.blood;

import android.app.NativeActivity;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.MediaStore;
import android.util.Log;

/**
 * Minimal NativeActivity trampoline that delegates file selection strictly to
 * Android's native ACTION_OPEN_DOCUMENT picker and passes the resolved filesystem
 * path straight back to the pure Blood/Vulkan engine over JNI.
 */
public class PickerActivity extends NativeActivity {
    private static final String TAG = "BloodPicker";
    private static final int REQ_PICK_IMAGE = 1042;
    private static volatile PickerActivity sInstance;

    static {
        try {
            System.loadLibrary("app");
        } catch (Throwable t) {
            Log.e(TAG, "loadLibrary(app) failed", t);
        }
    }

    private static native void nativeOnFilePicked(String path);

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        sInstance = this;
        super.onCreate(savedInstanceState);
    }

    @Override
    protected void onDestroy() {
        if (sInstance == this) sInstance = null;
        super.onDestroy();
    }

    public static void openSystemPicker() {
        final PickerActivity act = sInstance;
        if (act == null) return;
        act.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                try {
                    Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                    intent.addCategory(Intent.CATEGORY_OPENABLE);
                    intent.setType("*/*");
                    intent.putExtra(Intent.EXTRA_LOCAL_ONLY, true);
                    act.startActivityForResult(intent, REQ_PICK_IMAGE);
                } catch (Throwable t) {
                    Log.e(TAG, "ACTION_OPEN_DOCUMENT failed", t);
                    nativeOnFilePicked("");
                }
            }
        });
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode == REQ_PICK_IMAGE) {
            String path = "";
            if (resultCode == RESULT_OK && data != null && data.getData() != null) {
                path = resolveUriToPath(data.getData());
            }
            nativeOnFilePicked(path != null ? path : "");
            return;
        }
        super.onActivityResult(requestCode, resultCode, data);
    }

    private String resolveUriToPath(Uri uri) {
        if ("file".equalsIgnoreCase(uri.getScheme())) {
            return uri.getPath();
        }
        try {
            if (DocumentsContract.isDocumentUri(this, uri)) {
                String auth = uri.getAuthority();
                String docId = DocumentsContract.getDocumentId(uri);
                if ("com.android.externalstorage.documents".equals(auth)) {
                    String[] parts = docId.split(":", 2);
                    String type = parts[0];
                    String rel = parts.length > 1 ? parts[1] : "";
                    if ("primary".equalsIgnoreCase(type)) {
                        return Environment.getExternalStorageDirectory().getAbsolutePath()
                                + (rel.isEmpty() ? "" : "/" + rel);
                    }
                    return "/storage/" + type + (rel.isEmpty() ? "" : "/" + rel);
                }
                if ("com.android.providers.downloads.documents".equals(auth)) {
                    if (docId.startsWith("raw:")) {
                        return docId.substring(4);
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "DocumentUri resolve failed: " + t);
        }
        // Fallback: query _data column when provided
        Cursor c = null;
        try {
            c = getContentResolver().query(uri, new String[]{MediaStore.MediaColumns.DATA}, null, null, null);
            if (c != null && c.moveToFirst()) {
                int idx = c.getColumnIndex(MediaStore.MediaColumns.DATA);
                if (idx >= 0) {
                    String p = c.getString(idx);
                    if (p != null && !p.isEmpty()) return p;
                }
            }
        } catch (Throwable ignored) {
        } finally {
            if (c != null) try { c.close(); } catch (Throwable ignored) {}
        }
        return "";
    }
}
