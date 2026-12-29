package com.m8emu.app;

import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.media.midi.MidiDevice;
import android.media.midi.MidiDeviceInfo;
import android.media.midi.MidiManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.Set;
import java.util.concurrent.CountDownLatch;

public class M8Activity extends SDLActivity {
    private static final String TAG = "M8Activity";
    private static final int REQ_PICK_FIRMWARE = 0x4D38;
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

        String dataDir = getFilesDir().getAbsolutePath();
        nativeSetEnv("M8_DATA_DIR", dataDir);

        initMidi();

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

        File filesDir = getFilesDir();
        File hexFile = new File(filesDir, FIRMWARE_HEX);
        if (hexFile.isFile() && hexFile.length() > 0) {
            return hexFile.getAbsolutePath();
        }

        File binFile = new File(filesDir, FIRMWARE_BIN);
        if (binFile.isFile() && binFile.length() > 0) {
            return binFile.getAbsolutePath();
        }

        return null;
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

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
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
