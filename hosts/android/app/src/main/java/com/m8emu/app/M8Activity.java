package com.m8emu.app;

import android.Manifest;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.media.midi.MidiDevice;
import android.media.midi.MidiDeviceInfo;
import android.media.midi.MidiManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.util.Log;
import android.view.Window;
import android.view.WindowInsetsController;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.FileReader;
import java.io.IOException;
import java.io.InputStream;
import java.util.Set;
import java.util.concurrent.CountDownLatch;

public class M8Activity extends SDLActivity {
    private static final String TAG = "M8Activity";
    private static final int CMD_SET_BG_COLOR = 0x8001;
    private static final int REQ_PICK_FIRMWARE = 0x4D38;
    private static final int REQ_MANAGE_STORAGE = 0x4D39;
    private static final int REQ_PICK_FOLDER = 0x4D3A;
    private static final int REQ_LEGACY_STORAGE = 0x4D3B;
    private static final String PREFS_NAME = "m8emu_prefs";
    private static final String PREF_STORAGE_DIR = "storage_dir";
    private static final String PREF_STORAGE_SETUP_DONE = "storage_setup_done";
    private static final String EXTRA_FIRMWARE_PATH = "firmware_path";
    private static final String FIRMWARE_HEX = "firmware.hex";
    private static final String FIRMWARE_BIN = "firmware.bin";

    private static native void nativeSetEnv(String key, String value);
    private static native void nativeAttachMidiDevice(MidiDevice device);
    private static native void nativeDetachMidiDevice();

    private final CountDownLatch mFirmwareLatch = new CountDownLatch(1);
    private volatile String mFirmwarePath = null;
    private volatile boolean mCancelled = false;

    private final Handler mMainHandler = new Handler(Looper.getMainLooper());
    private MidiManager mMidiManager = null;
    private MidiDeviceInfo mActiveMidiInfo = null;
    private MidiDevice mActiveMidiDevice = null;
    private boolean mMidiCallbackRegistered = false;
    private boolean mMidiAttached = false;

    private final MidiManager.DeviceCallback mMidiCallback = new MidiManager.DeviceCallback() {
        @Override
        public void onDeviceAdded(MidiDeviceInfo device) {
            if (mActiveMidiInfo == null) {
                openMidiDevice(device);
            }
        }

        @Override
        public void onDeviceRemoved(MidiDeviceInfo device) {
            if (mActiveMidiInfo != null && mActiveMidiInfo.getId() == device.getId()) {
                detachActiveMidiDevice();
                attachFirstAvailableMidiDevice();
            }
        }
    };

    @Override
    protected String[] getLibraries() {
        return new String[] {
            "SDL3",
            "m8rt",
            "main"
        };
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        if (mBrokenLibraries) {
            mCancelled = true;
            mFirmwareLatch.countDown();
            return;
        }

        initMidi();

        setupStorageThenFirmware();
    }

    @Override
    protected boolean onUnhandledMessage(int command, Object param) {
        if (command == CMD_SET_BG_COLOR && param instanceof Integer) {
            int rgb = ((Integer) param) & 0x00FFFFFF;
            int argb = 0xFF000000 | rgb;
            int r = (rgb >> 16) & 0xFF;
            int g = (rgb >> 8) & 0xFF;
            int b = rgb & 0xFF;
            boolean lightBg = ((r * 299 + g * 587 + b * 114) / 1000) > 160;
            Window window = getWindow();
            if (window != null) {
                window.getDecorView().setBackgroundColor(argb);
                applySystemBarColor(window, argb, lightBg);
            }
            return true;
        }
        return super.onUnhandledMessage(command, param);
    }

    @SuppressWarnings("deprecation")
    private static void applySystemBarColor(Window window, int argb, boolean lightBg) {
        window.setStatusBarColor(argb);
        window.setNavigationBarColor(argb);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            WindowInsetsController controller = window.getInsetsController();
            if (controller != null) {
                int mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                    | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
                controller.setSystemBarsAppearance(lightBg ? mask : 0, mask);
            }
        }
    }

    private void setupStorageThenFirmware() {
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        if (prefs.getBoolean(PREF_STORAGE_SETUP_DONE, false)) {
            proceedToFirmwareSetup();
            return;
        }
        if (hasAllFilesAccess(this)) {
            showFolderChoiceDialog();
        } else {
            showStoragePermissionDialog();
        }
    }

    private void proceedToFirmwareSetup() {
        String existingFirmware = findExistingFirmware();
        if (existingFirmware != null) {
            activateFirmware(existingFirmware);
        } else {
            showFirmwarePrompt();
        }
    }

    @Override
    protected void main() {
        try {
            mFirmwareLatch.await();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return;
        }

        if (mCancelled || mFirmwarePath == null) {
            return;
        }

        File dataDir = getStorageDir(this);
        File extFilesDir = getExternalFilesDir(null);
        if (extFilesDir != null && !extFilesDir.equals(dataDir)) {
            migrateLegacyCardIfNeeded(extFilesDir, dataDir);
        }
        migrateLegacyCardIfNeeded(getFilesDir(), dataDir);
        invalidateStaleSessionIfCardReplaced(dataDir);
        if (!mBrokenLibraries) {
            nativeSetEnv("M8_DATA_DIR", dataDir.getAbsolutePath());
        }

        super.main();
    }

    @Override
    protected void onDestroy() {
        mCancelled = true;
        mFirmwareLatch.countDown();
        shutdownMidi();
        super.onDestroy();
    }

    private String findExistingFirmware() {
        Intent intent = getIntent();
        if (intent != null) {
            String extraPath = intent.getStringExtra(EXTRA_FIRMWARE_PATH);
            if (extraPath != null && !extraPath.isEmpty()) {
                File extraFile = new File(extraPath);
                if (extraFile.isFile() && extraFile.canRead() && extraFile.length() > 0) {
                    return extraFile.getAbsolutePath();
                }
                Log.w(TAG, "Ignoring unreadable firmware_path extra: " + extraPath);
            }
        }

        File[] searchDirs = {
            getFilesDir(),
            getStorageDir(this),
            getExternalFilesDir(null)
        };
        for (File dir : searchDirs) {
            if (dir == null) {
                continue;
            }
            File hexFile = new File(dir, FIRMWARE_HEX);
            if (hexFile.isFile() && hexFile.length() > 0) {
                return hexFile.getAbsolutePath();
            }
            File binFile = new File(dir, FIRMWARE_BIN);
            if (binFile.isFile() && binFile.length() > 0) {
                return binFile.getAbsolutePath();
            }
        }

        return null;
    }

    static boolean hasAllFilesAccess(Context context) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            return Environment.isExternalStorageManager();
        }
        return context.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE)
            == PackageManager.PERMISSION_GRANTED;
    }

    static File getStorageDir(Context context) {
        if (hasAllFilesAccess(context)) {
            SharedPreferences prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            String saved = prefs.getString(PREF_STORAGE_DIR, null);
            if (saved != null && !saved.isEmpty()) {
                File custom = new File(saved);
                if (custom.isDirectory() || custom.mkdirs()) {
                    return custom;
                }
            }
            File def = new File(Environment.getExternalStorageDirectory(), "m8emu");
            if (def.isDirectory() || def.mkdirs()) {
                return def;
            }
        }
        File ext = context.getExternalFilesDir(null);
        if (ext != null && (ext.isDirectory() || ext.mkdirs())) {
            return ext;
        }
        return context.getFilesDir();
    }

    private static File resolveTreeUriToDir(Uri treeUri) {
        if (treeUri == null) {
            return null;
        }
        String docId;
        try {
            docId = DocumentsContract.getTreeDocumentId(treeUri);
        } catch (IllegalArgumentException e) {
            return null;
        }
        if (docId == null || docId.isEmpty()) {
            return null;
        }
        String[] parts = docId.split(":", 2);
        String type = parts[0];
        String rel = parts.length > 1 ? parts[1] : "";
        File candidate;
        if ("primary".equalsIgnoreCase(type)) {
            candidate = rel.isEmpty()
                ? Environment.getExternalStorageDirectory()
                : new File(Environment.getExternalStorageDirectory(), rel);
        } else {
            File volumeRoot = new File("/storage/" + type);
            candidate = rel.isEmpty() ? volumeRoot : new File(volumeRoot, rel);
        }
        if ((candidate.isDirectory() || candidate.mkdirs()) && candidate.canWrite()) {
            return candidate;
        }
        return null;
    }

    static void clearSessionFiles(File dataDir) {
        String[] names = {
            "card.img.session",
            "card.img.session.0",
            "card.img.session.1",
            "card.img.bak",
            "card.img.stamp"
        };
        for (String name : names) {
            File f = new File(dataDir, name);
            if (f.exists() && !f.delete()) {
                Log.w(TAG, "Could not delete stale session file: " + f.getAbsolutePath());
            }
        }
    }

    private static boolean copyFileAtomic(File src, File dst) {
        File tmp = new File(dst.getParentFile(), dst.getName() + ".tmp");
        try (FileInputStream in = new FileInputStream(src);
             FileOutputStream out = new FileOutputStream(tmp)) {
            byte[] buf = new byte[65536];
            int n;
            while ((n = in.read(buf)) >= 0) {
                if (n > 0) {
                    out.write(buf, 0, n);
                }
            }
            out.getFD().sync();
        } catch (IOException e) {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            Log.e(TAG, "Failed copying " + src.getAbsolutePath() + " -> " + dst.getAbsolutePath(), e);
            return false;
        }
        if (tmp.length() != src.length()) {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            Log.e(TAG, "Copy length mismatch for " + dst.getName());
            return false;
        }
        if (dst.exists() && !dst.delete()) {
            Log.w(TAG, "Could not remove existing destination before rename: " + dst.getAbsolutePath());
        }
        if (!tmp.renameTo(dst)) {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            Log.e(TAG, "Failed renaming " + tmp.getAbsolutePath() + " -> " + dst.getAbsolutePath());
            return false;
        }
        return true;
    }

    private static void migrateLegacyCardIfNeeded(File internalDir, File targetDir) {
        if (internalDir.equals(targetDir)) {
            return;
        }
        File targetCard = new File(targetDir, "card.img");
        File legacyCard = new File(internalDir, "card.img");
        if (targetCard.exists() || !legacyCard.isFile()) {
            return;
        }
        Log.i(TAG, "Migrating card.img from " + internalDir + " to " + targetDir);
        if (!copyFileAtomic(legacyCard, targetCard) || targetCard.length() != legacyCard.length()) {
            return;
        }
        String[] extras = { "card.img.settings.nor", "card.img.bak" };
        for (String name : extras) {
            File src = new File(internalDir, name);
            File dst = new File(targetDir, name);
            if (src.isFile() && !dst.exists()) {
                copyFileAtomic(src, dst);
            }
        }
        File migrated = new File(internalDir, "card.img.migrated");
        if (migrated.exists()) {
            //noinspection ResultOfMethodCallIgnored
            migrated.delete();
        }
        if (!legacyCard.renameTo(migrated)) {
            Log.w(TAG, "Could not mark legacy card.img as migrated");
        }
        String[] stale = {
            "card.img.session",
            "card.img.session.0",
            "card.img.session.1",
            "card.img.stamp"
        };
        for (String name : stale) {
            File f = new File(internalDir, name);
            if (f.exists()) {
                //noinspection ResultOfMethodCallIgnored
                f.delete();
            }
        }
        Log.i(TAG, "Migration complete: " + targetCard.length() + " bytes");
    }

    private static void invalidateStaleSessionIfCardReplaced(File dataDir) {
        File card = new File(dataDir, "card.img");
        File stamp = new File(dataDir, "card.img.stamp");
        if (!card.isFile() || !stamp.isFile()) {
            return;
        }
        String recorded;
        try (BufferedReader reader = new BufferedReader(new FileReader(stamp))) {
            recorded = reader.readLine();
        } catch (IOException e) {
            Log.w(TAG, "Could not read card.img.stamp", e);
            return;
        }
        if (recorded == null) {
            return;
        }
        String current = card.length() + " " + (card.lastModified() / 1000L);
        if (!current.equals(recorded.trim())) {
            Log.i(TAG, "card.img changed externally (" + recorded.trim() + " -> " + current + "); clearing stale session");
            clearSessionFiles(dataDir);
        }
    }

    private void activateFirmware(String path) {
        mFirmwarePath = path;
        if (!mBrokenLibraries) {
            nativeSetEnv("M8_FIRMWARE", path);
        }
        Log.i(TAG, "Using firmware: " + path);
        mFirmwareLatch.countDown();
    }

    private void showFirmwarePrompt() {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        new AlertDialog.Builder(this)
            .setTitle(R.string.firmware_dialog_title)
            .setMessage(R.string.firmware_dialog_message)
            .setCancelable(false)
            .setPositiveButton(R.string.firmware_dialog_select, (dialog, which) -> launchFirmwarePicker())
            .setNegativeButton(R.string.firmware_dialog_quit, (dialog, which) -> {
                mCancelled = true;
                mFirmwareLatch.countDown();
                finish();
            })
            .show();
    }

    private void showFirmwareError(String detail) {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        new AlertDialog.Builder(this)
            .setTitle(R.string.firmware_error_title)
            .setMessage(getString(R.string.firmware_error_message, detail))
            .setCancelable(false)
            .setPositiveButton(R.string.firmware_dialog_select, (dialog, which) -> launchFirmwarePicker())
            .setNegativeButton(R.string.firmware_dialog_quit, (dialog, which) -> {
                mCancelled = true;
                mFirmwareLatch.countDown();
                finish();
            })
            .show();
    }

    private void launchFirmwarePicker() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        try {
            startActivityForResult(intent, REQ_PICK_FIRMWARE);
        } catch (ActivityNotFoundException e) {
            Log.e(TAG, "No document picker available", e);
            showFirmwareError(e.getMessage());
        }
    }

    private void showStoragePermissionDialog() {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        new AlertDialog.Builder(this)
            .setTitle(R.string.storage_perm_title)
            .setMessage(R.string.storage_perm_message)
            .setCancelable(false)
            .setPositiveButton(R.string.storage_perm_grant, (dialog, which) -> requestAllFilesAccess())
            .setNegativeButton(R.string.storage_perm_skip, (dialog, which) -> {
                getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                    .edit()
                    .putBoolean(PREF_STORAGE_SETUP_DONE, true)
                    .apply();
                proceedToFirmwareSetup();
            })
            .show();
    }

    private void requestAllFilesAccess() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
            intent.setData(Uri.parse("package:" + getPackageName()));
            try {
                startActivityForResult(intent, REQ_MANAGE_STORAGE);
            } catch (ActivityNotFoundException e) {
                try {
                    startActivityForResult(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION), REQ_MANAGE_STORAGE);
                } catch (ActivityNotFoundException e2) {
                    Log.w(TAG, "No all-files-access settings screen available", e2);
                    getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                        .edit()
                        .putBoolean(PREF_STORAGE_SETUP_DONE, true)
                        .apply();
                    proceedToFirmwareSetup();
                }
            }
        } else {
            requestPermissions(new String[] {
                Manifest.permission.WRITE_EXTERNAL_STORAGE,
                Manifest.permission.READ_EXTERNAL_STORAGE
            }, REQ_LEGACY_STORAGE);
        }
    }

    private void showFolderChoiceDialog() {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        new AlertDialog.Builder(this)
            .setTitle(R.string.storage_folder_title)
            .setMessage(R.string.storage_folder_message)
            .setCancelable(false)
            .setPositiveButton(R.string.storage_folder_default, (dialog, which) -> {
                File def = new File(Environment.getExternalStorageDirectory(), "m8emu");
                getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                    .edit()
                    .putString(PREF_STORAGE_DIR, def.getAbsolutePath())
                    .putBoolean(PREF_STORAGE_SETUP_DONE, true)
                    .apply();
                proceedToFirmwareSetup();
            })
            .setNeutralButton(R.string.storage_folder_pick, (dialog, which) -> launchFolderPicker())
            .show();
    }

    private void showFolderErrorDialog() {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        new AlertDialog.Builder(this)
            .setTitle(R.string.storage_folder_error_title)
            .setMessage(R.string.storage_folder_error_message)
            .setCancelable(false)
            .setPositiveButton(R.string.storage_folder_retry, (dialog, which) -> showFolderChoiceDialog())
            .show();
    }

    private void launchFolderPicker() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        try {
            startActivityForResult(intent, REQ_PICK_FOLDER);
        } catch (ActivityNotFoundException e) {
            Log.e(TAG, "No folder picker available", e);
            showFolderErrorDialog();
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        if (requestCode == REQ_LEGACY_STORAGE) {
            if (hasAllFilesAccess(this)) {
                showFolderChoiceDialog();
            } else {
                showStoragePermissionDialog();
            }
            return;
        }
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode == REQ_MANAGE_STORAGE) {
            if (hasAllFilesAccess(this)) {
                showFolderChoiceDialog();
            } else {
                showStoragePermissionDialog();
            }
            return;
        }
        if (requestCode == REQ_PICK_FOLDER) {
            if (resultCode != RESULT_OK || data == null || data.getData() == null) {
                showFolderChoiceDialog();
                return;
            }
            File resolved = resolveTreeUriToDir(data.getData());
            if (resolved == null) {
                showFolderErrorDialog();
                return;
            }
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .edit()
                .putString(PREF_STORAGE_DIR, resolved.getAbsolutePath())
                .putBoolean(PREF_STORAGE_SETUP_DONE, true)
                .apply();
            Log.i(TAG, "Selected SD card storage folder: " + resolved.getAbsolutePath());
            proceedToFirmwareSetup();
            return;
        }
        if (requestCode == REQ_PICK_FIRMWARE) {
            if (resultCode != RESULT_OK || data == null || data.getData() == null) {
                showFirmwarePrompt();
                return;
            }
            Uri uri = data.getData();
            copyFirmwareAsync(uri);
            return;
        }
        super.onActivityResult(requestCode, resultCode, data);
    }

    private void copyFirmwareAsync(Uri uri) {
        new Thread(() -> {
            File destFile = new File(getFilesDir(), FIRMWARE_HEX);
            File tempFile = new File(getFilesDir(), FIRMWARE_HEX + ".tmp");
            try (InputStream in = getContentResolver().openInputStream(uri);
                 FileOutputStream out = new FileOutputStream(tempFile)) {
                if (in == null) {
                    throw new IOException("Unable to open selected document");
                }
                byte[] buffer = new byte[16384];
                long total = 0;
                int n;
                while ((n = in.read(buffer)) >= 0) {
                    if (n > 0) {
                        out.write(buffer, 0, n);
                        total += n;
                    }
                }
                out.getFD().sync();
                if (total == 0) {
                    throw new IOException("Selected file is empty");
                }
            } catch (IOException | SecurityException e) {
                //noinspection ResultOfMethodCallIgnored
                tempFile.delete();
                Log.e(TAG, "Failed to copy firmware", e);
                mMainHandler.post(() -> showFirmwareError(
                    e.getMessage() != null ? e.getMessage() : e.getClass().getSimpleName()));
                return;
            }

            if (destFile.exists() && !destFile.delete()) {
                Log.w(TAG, "Could not remove old firmware file before rename");
            }
            if (!tempFile.renameTo(destFile)) {
                //noinspection ResultOfMethodCallIgnored
                tempFile.delete();
                mMainHandler.post(() -> showFirmwareError("Could not save firmware file"));
                return;
            }

            mMainHandler.post(() -> activateFirmware(destFile.getAbsolutePath()));
        }, "M8FirmwareCopy").start();
    }

    private void initMidi() {
        if (!getPackageManager().hasSystemFeature(PackageManager.FEATURE_MIDI)) {
            Log.i(TAG, "MIDI feature not reported on this device");
            return;
        }
        mMidiManager = (MidiManager) getSystemService(Context.MIDI_SERVICE);
        if (mMidiManager == null) {
            return;
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            mMidiManager.registerDeviceCallback(
                MidiManager.TRANSPORT_MIDI_BYTE_STREAM,
                command -> mMainHandler.post(command),
                mMidiCallback);
        } else {
            mMidiManager.registerDeviceCallback(mMidiCallback, mMainHandler);
        }
        mMidiCallbackRegistered = true;

        attachFirstAvailableMidiDevice();
    }

    private void attachFirstAvailableMidiDevice() {
        if (mMidiManager == null || mActiveMidiInfo != null || mCancelled) {
            return;
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            Set<MidiDeviceInfo> devices = mMidiManager.getDevicesForTransport(
                MidiManager.TRANSPORT_MIDI_BYTE_STREAM);
            for (MidiDeviceInfo info : devices) {
                if (isUsableMidiDevice(info)) {
                    openMidiDevice(info);
                    return;
                }
            }
        } else {
            @SuppressWarnings("deprecation")
            MidiDeviceInfo[] devices = mMidiManager.getDevices();
            for (MidiDeviceInfo info : devices) {
                if (isUsableMidiDevice(info)) {
                    openMidiDevice(info);
                    return;
                }
            }
        }
    }

    private static boolean isUsableMidiDevice(MidiDeviceInfo info) {
        return info != null && (info.getInputPortCount() > 0 || info.getOutputPortCount() > 0);
    }

    private void openMidiDevice(MidiDeviceInfo info) {
        if (mMidiManager == null || !isUsableMidiDevice(info) || mCancelled) {
            return;
        }
        mActiveMidiInfo = info;
        mMidiManager.openDevice(info, device -> {
            if (mCancelled || mActiveMidiInfo == null || mActiveMidiInfo.getId() != info.getId()) {
                closeQuietly(device);
                return;
            }
            if (device == null) {
                Log.w(TAG, "Failed to open MIDI device: " + info.getId());
                mActiveMidiInfo = null;
                return;
            }
            mActiveMidiDevice = device;
            if (!mBrokenLibraries) {
                nativeAttachMidiDevice(device);
                mMidiAttached = true;
            }
            Log.i(TAG, "Attached MIDI device id=" + info.getId());
        }, mMainHandler);
    }

    private void detachActiveMidiDevice() {
        if (mMidiAttached && !mBrokenLibraries) {
            nativeDetachMidiDevice();
            mMidiAttached = false;
        }
        if (mActiveMidiDevice != null) {
            closeQuietly(mActiveMidiDevice);
            mActiveMidiDevice = null;
        }
        mActiveMidiInfo = null;
    }

    private void shutdownMidi() {
        if (mMidiManager != null && mMidiCallbackRegistered) {
            try {
                mMidiManager.unregisterDeviceCallback(mMidiCallback);
            } catch (Exception e) {
                Log.w(TAG, "Error unregistering MIDI callback", e);
            }
            mMidiCallbackRegistered = false;
        }
        detachActiveMidiDevice();
    }

    private static void closeQuietly(MidiDevice device) {
        if (device == null) {
            return;
        }
        try {
            device.close();
        } catch (IOException ignored) {
        }
    }
}
