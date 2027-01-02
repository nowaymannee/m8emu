package com.m8emu.app;

import android.Manifest;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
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
    private static final int CMD_OPEN_SETTINGS = 0x8002;
    private static final int CMD_OPEN_ABOUT = 0x8003;
    private static final int REQ_PICK_FIRMWARE = 0x4D38;
    private static final int REQ_MANAGE_STORAGE = 0x4D39;
    private static final int REQ_PICK_FOLDER = 0x4D3A;
    private static final int REQ_LEGACY_STORAGE = 0x4D3B;
    private static final int REQ_SWAP_FIRMWARE = 0x4D3C;
    private static final int REQ_CHANGE_FOLDER_PERM = 0x4D3D;
    private static final int REQ_CHANGE_FOLDER_PICK = 0x4D3E;
    private static final int REQ_CHANGE_FOLDER_LEGACY_PERM = 0x4D3F;
    private static final String PREFS_NAME = "m8emu_prefs";
    private static final String PREF_STORAGE_DIR = "storage_dir";
    private static final String PREF_STORAGE_MODE = "storage_mode";
    private static final String STORAGE_MODE_IMAGE = "image";
    private static final String STORAGE_MODE_VVFAT = "vvfat";
    private static final String PREF_STORAGE_SETUP_DONE = "storage_setup_done";
    private static final String PREF_TOUCH_KEYPAD = "touch_keypad";
    private static final String PREF_KEYPAD_THEME = "keypad_theme";
    private static final String PREF_THEME_BARS = "theme_bars";
    private static final String[] KEYPAD_THEME_NAMES = {
        "Fine Line Light",
        "Bold Hardware",
        "Soft Rounded",
        "Technical Flat",
        "Vector Comparison"
    };
    private static final String EXTRA_FIRMWARE_PATH = "firmware_path";
    private static final String FIRMWARE_HEX = "firmware.hex";
    private static final String FIRMWARE_BIN = "firmware.bin";

    private static native void nativeSetEnv(String key, String value);
    private static native void nativeAttachMidiDevice(MidiDevice device);
    private static native void nativeDetachMidiDevice();
    private static native void nativeSetKeypadVisible(boolean visible);
    private static native void nativeSetKeypadTheme(int theme);
    private static native void nativeSetThemeBars(boolean enabled);
    private static native void nativeRequestQuit();

    private final CountDownLatch mFirmwareLatch = new CountDownLatch(1);
    private volatile String mFirmwarePath = null;
    private volatile boolean mCancelled = false;
    private volatile int mLastBgRgb = 0;
    private volatile boolean mThemeBarsEnabled = true;
    private volatile boolean mClearSessionOnExit = false;
    private volatile boolean mRelaunchOnExit = false;
    private volatile File mPendingMigrateFromDir = null;
    private volatile File mPendingMigrateToDir = null;
    private AlertDialog mSettingsDialog = null;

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

        mThemeBarsEnabled = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .getBoolean(PREF_THEME_BARS, true);

        setupStorageThenFirmware();
    }

    private static boolean hasHardwareQwerty(Context context) {
        Configuration cfg = context.getResources().getConfiguration();
        return cfg.keyboard == Configuration.KEYBOARD_QWERTY;
    }

    private boolean isTouchKeypadEnabled() {
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        return prefs.getBoolean(PREF_TOUCH_KEYPAD, !hasHardwareQwerty(this));
    }

    private int getKeypadThemeIndex() {
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        int idx = prefs.getInt(PREF_KEYPAD_THEME, 0);
        return Math.max(0, Math.min(KEYPAD_THEME_NAMES.length - 1, idx));
    }

    private void applyBarColorFromState() {
        int rgb = mThemeBarsEnabled ? (mLastBgRgb & 0x00FFFFFF) : 0;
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
    }

    @Override
    protected boolean onUnhandledMessage(int command, Object param) {
        if (command == CMD_SET_BG_COLOR && param instanceof Integer) {
            mLastBgRgb = ((Integer) param) & 0x00FFFFFF;
            applyBarColorFromState();
            return true;
        }
        if (command == CMD_OPEN_SETTINGS) {
            showSettingsDialog();
            return true;
        }
        if (command == CMD_OPEN_ABOUT) {
            showAboutDialog();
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
        clearSessionFiles(dataDir);
        boolean touchKeypad = isTouchKeypadEnabled();
        int keypadTheme = getKeypadThemeIndex();
        mThemeBarsEnabled = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .getBoolean(PREF_THEME_BARS, true);
        String storageMode = getStorageMode();
        String vvfatPath = "";
        if (STORAGE_MODE_VVFAT.equals(storageMode)) {
            File liveCardDir = new File(dataDir, "LiveCard");
            if (liveCardDir.isDirectory() || liveCardDir.mkdirs()) {
                vvfatPath = liveCardDir.getAbsolutePath();
            }
        }
        if (!mBrokenLibraries) {
            nativeSetEnv("M8_DATA_DIR", dataDir.getAbsolutePath());
            nativeSetEnv("M8_VVFAT_DIR", vvfatPath);
            nativeSetEnv("M8_ANDROID_KEYPAD", touchKeypad ? "1" : "0");
            nativeSetEnv("M8_ANDROID_KEYPAD_THEME", String.valueOf(keypadTheme));
            nativeSetEnv("M8_ANDROID_THEME_BARS", mThemeBarsEnabled ? "1" : "0");
        }

        super.main();

        File migFrom = mPendingMigrateFromDir;
        File migTo = mPendingMigrateToDir;
        if (migFrom != null && migTo != null && !migFrom.equals(migTo)) {
            migrateLegacyCardIfNeeded(migFrom, migTo);
        }
        if (mClearSessionOnExit) {
            clearSessionFiles(getStorageDir(this));
        }
        if (mRelaunchOnExit) {
            Intent restart = Intent.makeRestartActivityTask(getComponentName());
            startActivity(restart);
            Runtime.getRuntime().exit(0);
        }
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

    private static String shortDisplayPath(File dir) {
        if (dir == null) {
            return "unknown";
        }
        String path = dir.getAbsolutePath();
        String extRoot = Environment.getExternalStorageDirectory().getAbsolutePath();
        if (path.startsWith(extRoot)) {
            return "/sdcard" + path.substring(extRoot.length());
        }
        return path;
    }

    private void showSettingsDialog() {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        if (mSettingsDialog != null && mSettingsDialog.isShowing()) {
            mSettingsDialog.dismiss();
        }
        boolean touchKeypad = isTouchKeypadEnabled();
        int themeIdx = getKeypadThemeIndex();
        boolean themeBars = mThemeBarsEnabled;
        boolean useVvfat = STORAGE_MODE_VVFAT.equals(getStorageMode());
        String[] items = {
            "On-Screen Keypad: " + (touchKeypad ? "On" : "Off"),
            "Keypad Theme: " + KEYPAD_THEME_NAMES[themeIdx],
            "Theme-Matched Bars: " + (themeBars ? "On" : "Black"),
            "Storage Mode: " + (useVvfat ? "Live Folder (VVFAT)" : "Card Image (.img)"),
            "SD Card Folder (" + shortDisplayPath(getStorageDir(this)) + ")",
            "Swap Firmware (.hex / .bin)",
            "Reset / Cold Boot",
            "Quit"
        };
        mSettingsDialog = new AlertDialog.Builder(this)
            .setTitle(R.string.settings_title)
            .setItems(items, (dialog, which) -> {
                switch (which) {
                    case 0: {
                        boolean next = !isTouchKeypadEnabled();
                        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                            .edit()
                            .putBoolean(PREF_TOUCH_KEYPAD, next)
                            .apply();
                        if (!mBrokenLibraries) {
                            nativeSetKeypadVisible(next);
                        }
                        mMainHandler.post(this::showSettingsDialog);
                        break;
                    }
                    case 1: {
                        int next = (getKeypadThemeIndex() + 1) % KEYPAD_THEME_NAMES.length;
                        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                            .edit()
                            .putInt(PREF_KEYPAD_THEME, next)
                            .apply();
                        if (!mBrokenLibraries) {
                            nativeSetKeypadTheme(next);
                        }
                        mMainHandler.post(this::showSettingsDialog);
                        break;
                    }
                    case 2: {
                        boolean next = !mThemeBarsEnabled;
                        mThemeBarsEnabled = next;
                        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                            .edit()
                            .putBoolean(PREF_THEME_BARS, next)
                            .apply();
                        if (!mBrokenLibraries) {
                            nativeSetThemeBars(next);
                        }
                        applyBarColorFromState();
                        mMainHandler.post(this::showSettingsDialog);
                        break;
                    }
                    case 3:
                        showStorageModeConfirmDialog();
                        break;
                    case 4:
                        startChangeFolderFlow();
                        break;
                    case 5:
                        launchSwapFirmwarePicker();
                        break;
                    case 6:
                        showResetConfirmDialog();
                        break;
                    case 7:
                        if (!mBrokenLibraries) {
                            nativeRequestQuit();
                        } else {
                            finish();
                        }
                        break;
                    default:
                        break;
                }
            })
            .setNegativeButton(R.string.settings_close, (dialog, which) -> dialog.dismiss())
            .setOnDismissListener(dialog -> {
                if (mSettingsDialog == dialog) {
                    mSettingsDialog = null;
                }
            })
            .show();
    }

    private String getStorageMode() {
        String mode = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .getString(PREF_STORAGE_MODE, STORAGE_MODE_IMAGE);
        return STORAGE_MODE_VVFAT.equals(mode) ? STORAGE_MODE_VVFAT : STORAGE_MODE_IMAGE;
    }

    private void showStorageModeConfirmDialog() {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        boolean currentlyVvfat = STORAGE_MODE_VVFAT.equals(getStorageMode());
        String nextMode = currentlyVvfat ? STORAGE_MODE_IMAGE : STORAGE_MODE_VVFAT;
        String nextLabel = currentlyVvfat ? "Card Image (.img)" : "Live Folder (VVFAT)";
        String detail = currentlyVvfat
            ? "Switch back to card.img? Files inside LiveCard/ will not be deleted."
            : "Switch to Live Folder (VVFAT) backed by LiveCard/? Your existing card.img will not be modified or deleted. Changes take effect on relaunch.";
        new AlertDialog.Builder(this)
            .setTitle("Switch to " + nextLabel + "?")
            .setMessage(detail)
            .setPositiveButton("Switch & Relaunch", (dialog, which) -> {
                getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                    .edit()
                    .putString(PREF_STORAGE_MODE, nextMode)
                    .apply();
                mRelaunchOnExit = true;
                if (!mBrokenLibraries) {
                    nativeRequestQuit();
                } else {
                    finish();
                }
            })
            .setNegativeButton(R.string.reset_confirm_cancel, null)
            .show();
    }

    private void showAboutDialog() {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        String fwName = mFirmwarePath != null ? new File(mFirmwarePath).getName() : "none";
        String modeLabel = STORAGE_MODE_VVFAT.equals(getStorageMode())
            ? "Live Folder (VVFAT)"
            : "Card Image (.img)";
        String msg = "M8Emu v0.4.0-android.8\n\n"
            + "Storage Mode: " + modeLabel + "\n"
            + "SD Card: " + shortDisplayPath(getStorageDir(this)) + "\n"
            + "Firmware: " + fwName + "\n\n"
            + "Physical QWERTY Keys:\n"
            + "D-pad: W / A / S / D\n"
            + "OPT: K / I   EDIT: L / O\n"
            + "SHIFT: LSHIFT / V / B\n"
            + "PLAY: SPACE / ENTER\n"
            + "DELETE: BACKSPACE   RESET: R\n"
            + "Settings: Back / ESC";
        new AlertDialog.Builder(this)
            .setTitle(R.string.about_title)
            .setMessage(msg)
            .setPositiveButton(R.string.about_ok, null)
            .show();
    }

    private void showResetConfirmDialog() {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        new AlertDialog.Builder(this)
            .setTitle(R.string.reset_confirm_title)
            .setMessage(R.string.reset_confirm_message)
            .setPositiveButton(R.string.reset_confirm_ok, (dialog, which) -> {
                mClearSessionOnExit = true;
                mRelaunchOnExit = true;
                if (!mBrokenLibraries) {
                    nativeRequestQuit();
                } else {
                    finish();
                }
            })
            .setNegativeButton(R.string.reset_confirm_cancel, null)
            .show();
    }

    private void startChangeFolderFlow() {
        if (!hasAllFilesAccess(this)) {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
                intent.setData(Uri.parse("package:" + getPackageName()));
                try {
                    startActivityForResult(intent, REQ_CHANGE_FOLDER_PERM);
                } catch (ActivityNotFoundException e) {
                    try {
                        startActivityForResult(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION), REQ_CHANGE_FOLDER_PERM);
                    } catch (ActivityNotFoundException e2) {
                        Log.w(TAG, "No all-files-access settings screen available", e2);
                    }
                }
            } else {
                requestPermissions(new String[] {
                    Manifest.permission.WRITE_EXTERNAL_STORAGE,
                    Manifest.permission.READ_EXTERNAL_STORAGE
                }, REQ_CHANGE_FOLDER_LEGACY_PERM);
            }
            return;
        }
        showChangeFolderChoiceDialog();
    }

    private void showChangeFolderChoiceDialog() {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        new AlertDialog.Builder(this)
            .setTitle(R.string.storage_folder_title)
            .setMessage(R.string.storage_folder_message)
            .setPositiveButton(R.string.storage_folder_default, (dialog, which) -> {
                File def = new File(Environment.getExternalStorageDirectory(), "m8emu");
                applyChangedStorageFolder(def);
            })
            .setNeutralButton(R.string.storage_folder_pick, (dialog, which) -> {
                Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
                try {
                    startActivityForResult(intent, REQ_CHANGE_FOLDER_PICK);
                } catch (ActivityNotFoundException e) {
                    Log.e(TAG, "No folder picker available", e);
                }
            })
            .setNegativeButton(R.string.reset_confirm_cancel, null)
            .show();
    }

    private void applyChangedStorageFolder(File newDir) {
        if (newDir == null || (!newDir.isDirectory() && !newDir.mkdirs()) || !newDir.canWrite()) {
            new AlertDialog.Builder(this)
                .setTitle(R.string.storage_folder_error_title)
                .setMessage(R.string.storage_folder_error_message)
                .setPositiveButton(R.string.storage_folder_retry, (dialog, which) -> showChangeFolderChoiceDialog())
                .show();
            return;
        }
        File oldDir = getStorageDir(this);
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .putString(PREF_STORAGE_DIR, newDir.getAbsolutePath())
            .putBoolean(PREF_STORAGE_SETUP_DONE, true)
            .apply();
        if (!newDir.equals(oldDir)) {
            mPendingMigrateFromDir = oldDir;
            mPendingMigrateToDir = newDir;
            mRelaunchOnExit = true;
            if (!mBrokenLibraries) {
                nativeRequestQuit();
            } else {
                finish();
            }
        }
    }

    private void launchSwapFirmwarePicker() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        try {
            startActivityForResult(intent, REQ_SWAP_FIRMWARE);
        } catch (ActivityNotFoundException e) {
            Log.e(TAG, "No document picker available", e);
        }
    }

    private void swapFirmwareAsync(Uri uri) {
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
                Log.e(TAG, "Failed to swap firmware", e);
                return;
            }
            File oldBin = new File(getFilesDir(), FIRMWARE_BIN);
            if (oldBin.exists()) {
                //noinspection ResultOfMethodCallIgnored
                oldBin.delete();
            }
            if (destFile.exists() && !destFile.delete()) {
                Log.w(TAG, "Could not remove old firmware file before rename");
            }
            if (!tempFile.renameTo(destFile)) {
                //noinspection ResultOfMethodCallIgnored
                tempFile.delete();
                return;
            }
            mClearSessionOnExit = true;
            mRelaunchOnExit = true;
            if (!mBrokenLibraries) {
                nativeRequestQuit();
            } else {
                mMainHandler.post(this::finish);
            }
        }, "M8FirmwareSwap").start();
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
        if (requestCode == REQ_CHANGE_FOLDER_LEGACY_PERM) {
            if (hasAllFilesAccess(this)) {
                showChangeFolderChoiceDialog();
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
        if (requestCode == REQ_CHANGE_FOLDER_PERM) {
            if (hasAllFilesAccess(this)) {
                showChangeFolderChoiceDialog();
            }
            return;
        }
        if (requestCode == REQ_CHANGE_FOLDER_PICK) {
            if (resultCode != RESULT_OK || data == null || data.getData() == null) {
                return;
            }
            applyChangedStorageFolder(resolveTreeUriToDir(data.getData()));
            return;
        }
        if (requestCode == REQ_SWAP_FIRMWARE) {
            if (resultCode == RESULT_OK && data != null && data.getData() != null) {
                swapFirmwareAsync(data.getData());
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
