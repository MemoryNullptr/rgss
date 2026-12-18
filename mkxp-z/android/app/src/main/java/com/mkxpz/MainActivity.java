package com.mkxpz;

import android.annotation.SuppressLint;
import android.app.Activity;
import android.app.AlarmManager;
import android.app.PendingIntent;
import android.app.ProgressDialog;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.view.View;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.ViewGroup.LayoutParams;
import android.widget.TextView;
import android.widget.LinearLayout;
import android.widget.Toast;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Vibrator;
import android.os.VibrationEffect;
import android.os.storage.StorageManager;
import android.os.storage.OnObbStateChangeListener;
import android.net.Uri;
import android.util.Log;
import android.util.TypedValue;
import java.util.Locale;
import java.util.ArrayList;
import java.util.List;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

import org.libsdl.app.SDLActivity;
import com.mkxpz.gamepad.Gamepad;
import com.mkxpz.gamepad.GamepadConfig;
import com.mkxpz.gamepad.NativePad;
import com.mkxpz.launcher.SideMenu;
import com.mkxpz.launcher.ArchiveExtractor;
import com.mkxpz.launcher.SaveTransfer;
import com.mkxpz.launcher.SaveSync;
import com.mkxpz.launcher.GameBundle;

public class MainActivity extends SDLActivity
{
    // This activity inherits from SDLActivity activity.
    // Put your Java-side stuff here.

    private static final String TAG = "mkxp-z[Activity]";
    // Game files live in the app's own external files directory (e.g.
    // /storage/emulated/0/Android/data/com.mkxpz/files/mkxp-z), which needs no
    // storage permissions and is cleaned up on uninstall. Shared external
    // storage is deliberately not used for game assets.
    private static String GAME_PATH_DEFAULT;
    private static String GAME_PATH;
    // Archives the engine reads the game from, one per line (see main.cpp).
    // Empty when the game is a plain folder.
    @SuppressWarnings("unused")
    private static String GAME_ARCHIVES = "";
    private static String OBB_MAIN_FILENAME;
    private static boolean DEBUG = false;

    private static final String PREFS_NAME = "mkxpz_prefs";
    private static final String PREFS_GAME_PATH = "game_path";
    private static final String PREFS_FPS_OVERLAY = "fps_overlay_enabled";
    private static final int REQUEST_LOAD_ARCHIVE = 200;
    private static final int REQUEST_IMPORT_SAVES = 201;
    private static final int REQUEST_EXPORT_SAVES = 202;
    private static final int REQUEST_INSTALL_DATA = 203;

    // The game shipped inside this APK, or null (player for games loaded by hand).
    private GameBundle mBundle;
    private String mPendingDataName;
    private boolean mPreparing = false;
    // Copies the bundled game's saves to a folder the player can reach.
    private volatile SaveSync mSaveSync;
    private boolean mStorageAsked = false;
    private boolean mAskingStorage = false;

    protected boolean mStarted = false;

    protected static Handler mMainHandler;
    protected static StorageManager mStorageManager;
    protected static Vibrator mVibrator;

    protected static TextView tvFps;

    // FPS overlay toggle, read from native code (eventthread.cpp) to decide
    // whether to stream FPS updates into the Java overlay. Set on the UI
    // thread when the user flips the menu switch; read on the native thread.
    // Marked volatile for cross-thread visibility.
    protected static volatile boolean fpsOverlayEnabled = false;

    // In-screen gamepad
    private final Gamepad mGamepad = new Gamepad();
    // Controls shipped with the game, or null (then the built-in gamepad is on screen)
    private NativePad mPad;
    private boolean mGamepadInvisible = false;

    // Slide-out launcher menu
    private SideMenu mSideMenu;
    private boolean mEdgeTracking = false;
    private float mEdgeStartRawX = 0f;

    private void runSDLThread()
    {
        if (!mStarted) {
            Log.i(TAG, "Game path: " + GAME_PATH);
        }

        mStarted = true;

        // Run (resume) native SDL thread
        if (mHasMultiWindow) {
            resumeNativeThread();
        }
    }

    OnObbStateChangeListener obbListener = new OnObbStateChangeListener()
    {
        @Override
        public void onObbStateChange(String path, int state)
        {
            super.onObbStateChange(path, state);

            Log.v(TAG, "OBB state of " + path + " changed to " + state);

            switch (state)
            {
                case OnObbStateChangeListener.MOUNTED:
                    String obbPath = mStorageManager.getMountedObbPath(path);
                    Log.v(TAG, "OBB " + path + " is mounted to " + obbPath);
                    GAME_PATH = obbPath;
                    break;

                case OnObbStateChangeListener.UNMOUNTED:
                    Log.v(TAG, "OBB " + path + " is unmounted");
                    GAME_PATH = GAME_PATH_DEFAULT;
                    break;

                default:
                    Log.e(TAG, "Failed to mount OBB " + path + ": Got state " + state);
                    break;
            }

            runSDLThread();
        }
    };

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data)
    {
        if (requestCode == REQUEST_LOAD_ARCHIVE) {
            if (resultCode == RESULT_OK && data != null && data.getData() != null) {
                loadGameArchive(data.getData());
            }
        } else if (requestCode == REQUEST_IMPORT_SAVES) {
            if (resultCode == RESULT_OK && data != null) {
                importSaves(data);
            }
        } else if (requestCode == REQUEST_EXPORT_SAVES) {
            if (resultCode == RESULT_OK && data != null && data.getData() != null) {
                exportSaves(data.getData());
            }
        } else if (requestCode == REQUEST_INSTALL_DATA) {
            if (resultCode == RESULT_OK && data != null && data.getData() != null) {
                installPickedData(data.getData());
            } else {
                startBundledGame();
            }
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState)
    {
        // Use the whole screen, the strip beside the camera cutout included.
        // Left out, that strip makes the usable screen narrower on one side:
        // the game is no longer centred on the glass and on-screen controls
        // placed by percentage land further in than their designer set them.
        if (Build.VERSION.SDK_INT >= 28) {
            android.view.WindowManager.LayoutParams attrs = getWindow().getAttributes();
            attrs.layoutInDisplayCutoutMode =
                android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(attrs);
        }

        super.onCreate(savedInstanceState);

        // If SDL failed to initialize (for example a native library could not
        // be loaded), the SDL bootstrap already shows its own error dialog and
        // leaves the SDL context/surface unset. Don't build the overlay UI on
        // top of that, or we'd crash dereferencing a null context.
        if (mBrokenLibraries) {
            return;
        }

        // Game files live in the app's own external files directory.
        File gameRootBase = getExternalFilesDir(null);
        if (gameRootBase == null)
            gameRootBase = getFilesDir();
        GAME_PATH_DEFAULT = new File(gameRootBase, "mkxp-z").getAbsolutePath();
        GAME_PATH = GAME_PATH_DEFAULT;

        // An APK built for one game carries it; the game folder is then fixed.
        mBundle = GameBundle.read(this);
        if (mBundle != null) {
            GAME_PATH_DEFAULT = mBundle.gameDir(this).getAbsolutePath();
            GAME_PATH = GAME_PATH_DEFAULT;
        }

        mMainHandler = new Handler(getMainLooper());

        mStorageManager = (StorageManager) getSystemService(STORAGE_SERVICE);
        mVibrator = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);

        // Get main OBB filepath
        final String obbPrefix = "main"; // "main", "patch"
        final int obbVersion = 1;
        OBB_MAIN_FILENAME = getObbDir() + "/" + obbPrefix + "." + obbVersion + "." + getPackageName() + ".obb";

        // Get Debug flag
        try {
            ActivityInfo actInfo = getPackageManager().getActivityInfo(this.getComponentName(), PackageManager.GET_META_DATA);
            DEBUG = actInfo.metaData.getBoolean("mkxp_debug");
        } catch (PackageManager.NameNotFoundException e) {
            Log.w(TAG, "Failed to set debug flag: " + e);
            e.printStackTrace();
        }

        // Setup in-screen gamepad
        mGamepadInvisible = (isAndroidTV() || isChromebook());
        GamepadConfig gpadConfig = new GamepadConfig();
        mGamepad.init(gpadConfig, mGamepadInvisible);
        mGamepad.setOnKeyDownListener(SDLActivity::onNativeKeyDown);
        mGamepad.setOnKeyUpListener(SDLActivity::onNativeKeyUp);

        if (mLayout != null) {
            // Controls shipped with the game (designed in the packager's
            // editor) take the place of the built-in gamepad.
            if (NativePad.isAvailable(getAssets())) {
                mPad = NativePad.create(this);
                if (mPad != null) {
                    mLayout.addView(mPad, new android.view.ViewGroup.LayoutParams(
                        android.view.ViewGroup.LayoutParams.MATCH_PARENT,
                        android.view.ViewGroup.LayoutParams.MATCH_PARENT));
                }
            }
            if (mPad == null)
                mGamepad.attachTo(this, mLayout);
        }

        // Setup FPS textview (a high-visibility overlay in the top-left corner).
        tvFps = new TextView(this);
        tvFps.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        tvFps.setTextColor(Color.WHITE);
        tvFps.setTypeface(Typeface.DEFAULT_BOLD);
        tvFps.setShadowLayer(2f, 0f, 1f, Color.BLACK);

        GradientDrawable fpsBg = new GradientDrawable();
        fpsBg.setColor(0xCC000000);
        fpsBg.setCornerRadius(dpPx(6));
        tvFps.setBackground(fpsBg);
        tvFps.setPadding(dpPx(10), dpPx(4), dpPx(10), dpPx(4));
        tvFps.setVisibility(View.GONE);

        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT);
        params.setMargins(16, 16, 0, 0);
        tvFps.setLayoutParams(params);

        mLayout.addView(tvFps);

        // Restore a previously loaded game path (survives process restarts).
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        String savedGamePath = prefs.getString(PREFS_GAME_PATH, null);
        if (mBundle == null && savedGamePath != null && new File(savedGamePath).isDirectory()) {
            GAME_PATH = savedGamePath;
        }

        // Restore the FPS overlay toggle. The switch is in the launcher menu,
        // which a bundled game does not have: there the overlay stays off
        // (a value left on by an older build could never be turned off).
        fpsOverlayEnabled = mBundle == null && prefs.getBoolean(PREFS_FPS_OVERLAY, false);

        // The slide-out launcher menu belongs to the player for games loaded
        // by hand. An APK built for one game has nothing to load, and its
        // saves are in a shared folder already (SaveSync): no menu, so a
        // swipe from the edge of the screen is just a touch for the game.
        if (mBundle != null)
            return;

        // Setup the slide-out game launcher menu (on top of the SDL surface).
        mSideMenu = new SideMenu(this, mLayout);
        mSideMenu.setGamePath(GAME_PATH);
        mSideMenu.setFpsOverlayEnabled(fpsOverlayEnabled);
        mSideMenu.setOnFpsOverlayToggleListener(this::setFpsOverlayEnabled);
        mSideMenu.setOnLoadArchiveListener(this::pickGameArchive);
        mSideMenu.setOnImportSavesListener(this::pickImportSaves);
        mSideMenu.setOnExportSavesListener(this::pickExportSaves);

        // Briefly hint at the grab handle on first launch.
        mSideMenu.revealHandle();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults)
    {
        if (requestCode == SaveSync.REQUEST_STORAGE) {
            // Granted or not, the game starts: without the permission the
            // saves just stay inside the application.
            mAskingStorage = false;
            if (!mStarted && !mPreparing)
                startBundledGame();
            return;
        }
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
    }

    @Override
    protected void onPause()
    {
        // Leaving the screen is when a player goes looking for the save.
        if (mSaveSync != null)
            mSaveSync.flush();
        super.onPause();
    }

    @Override
    protected void onStart()
    {
        super.onStart();

        if (!mStarted) {
            if (mBundle != null) {
                // This APK was built for one game: get it ready and start it.
                if (!mPreparing && !mAskingStorage)
                    startBundledGame();
            } else
            // Check for main OBB file
            if (new File(OBB_MAIN_FILENAME).exists()) {
                Log.v(TAG, "Main OBB file found, starting with main OBB mount");

                // Try to mount main OBB file
                mStorageManager.mountObb(OBB_MAIN_FILENAME, null, obbListener);
            } else if (hasGame(new File(GAME_PATH))) {
                Log.v(TAG, "Game found in " + GAME_PATH + ", starting");

                // Run from the game directory
                runSDLThread();
            } else {
                Log.v(TAG, "No game found in " + GAME_PATH + ", showing launcher menu");

                // No game yet: let the user load one through the slide-out menu.
                mSideMenu.open();
            }
        } else {
            // onStart: Resume SDL thread
            runSDLThread();
        }
    }

    @Override
    protected void onDestroy()
    {
        super.onDestroy();

        // HACK: Exiting the JVM (process) since Ruby does not like when we
        // try to re-initialize the Ruby VM in mkxp-z (JNI native library)
        // that leads to segmentation fault, even after cleaning up the VM.
        System.exit(0);
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent evt)
    {
        if (
            evt.getKeyCode() != KeyEvent.KEYCODE_BACK &&
            evt.getKeyCode() != KeyEvent.KEYCODE_VOLUME_UP &&
            evt.getKeyCode() != KeyEvent.KEYCODE_VOLUME_DOWN &&
            evt.getKeyCode() != KeyEvent.KEYCODE_VOLUME_MUTE &&
            evt.getKeyCode() != KeyEvent.KEYCODE_HEADSETHOOK
        ) {
            // Hide gamepad view on key events when visible
            if (!mGamepadInvisible) {
                mGamepad.hideView();
                mGamepadInvisible = true;
            }
        }

        if (mGamepad.processGamepadEvent(evt))
            return true;

        return super.dispatchKeyEvent(evt);
    }

    @Override
    public boolean dispatchTouchEvent(MotionEvent evt)
    {
        // Slide-out menu: a swipe right from the left screen edge opens it.
        handleEdgeSwipe(evt);

        // Show gamepad view on touch when hidden (but not while the menu is open).
        if ((mSideMenu == null || !mSideMenu.isOpen()) && mGamepadInvisible) {
            mGamepad.showView();
            mGamepadInvisible = false;
        }

        return super.dispatchTouchEvent(evt);
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent evt)
    {
        if (mGamepad.processDPadEvent(evt))
            return true;

        return super.onGenericMotionEvent(evt);
    }

    /**
     * This method is for arguments for launching native mkxp-z.
     *
     * @return arguments for the mkxp-z
     */
    @Override
    protected String[] getArguments()
    {
        String[] args;

        if (DEBUG) {
            // Arguments in Debug mode
            args = new String[] { "debug" };
        } else {
            // Arguments in normal mode
            args = new String[] {};
        }

        return args;
    }

    /**
     * This static method is used in native mkxp-z. (see eventthread.cpp)
     * This method updates text with given FPS count to FPS TextView in Activity.
     */
    @SuppressLint("SetTextI18n")
    @SuppressWarnings("unused")
    private static void updateFPSText(int num)
    {
        if (!fpsOverlayEnabled)
            return;

        mMainHandler.post(() -> {
            tvFps.setText(num + " FPS");
            tvFps.setVisibility(View.VISIBLE);
        });
    }

    /**
     * Applies the FPS overlay toggle (from the slide-out menu) and persists it;
     * the native side (eventthread.cpp) reads {@link #fpsOverlayEnabled} to
     * know whether to stream updates. The overlay becomes visible once the
     * first FPS value arrives (see {@link #updateFPSText}).
     */
    private void setFpsOverlayEnabled(boolean enabled)
    {
        fpsOverlayEnabled = enabled;
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
            .edit()
            .putBoolean(PREFS_FPS_OVERLAY, enabled)
            .apply();

        if (!enabled)
            tvFps.setVisibility(View.GONE);
    }

    /**
     * This static method is used in native mkxp-z. (see systemImpl.cpp)
     * This method returns a string of current device locale tag. (e.g. "en_US")
     *
     * @return string of locale tag
     */
    @SuppressWarnings("unused")
    private static String getSystemLanguage()
    {
        return Locale.getDefault().toString();
    }

    /**
     * This static method is used in native mkxp-z. (see android-binding.cpp)
     * This method returns a boolean indicating that the device has a vibrator or not.
     *
     * @return boolean
     */
    @SuppressWarnings("unused")
    private static boolean hasVibrator()
    {
        return mVibrator.hasVibrator();
    }

    /**
     * This static method is used in native mkxp-z. (see android-binding.cpp)
     * This method makes the device vibrate for the given number of milliseconds.
     *
     * @param duration milliseconds duration of vibration
     */
    @SuppressWarnings("unused")
    private static void vibrate(int duration)
    {
        if (duration >= 10000) {
            duration = 10000;
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            mVibrator.vibrate(VibrationEffect.createOneShot(duration, VibrationEffect.EFFECT_HEAVY_CLICK));
        } else {
            mVibrator.vibrate(duration);
        }
    }

    /**
     * This static method is used in native mkxp-z. (see android-binding.cpp)
     * This method turns off the current device vibration.
     */
    @SuppressWarnings("unused")
    private static void vibrateStop()
    {
        mVibrator.cancel();
    }

    /**
     * This static method is used in native mkxp-z. (see android-binding.cpp)
     * This method returns a boolean indicating the app is in multi window mode or not.
     * (Multi-window mode is supported from Android 7.0 Nougat (API 24) and higher.)
     *
     * @param activity current MainActivity instance
     * @return boolean
     */
    @SuppressWarnings("unused")
    private static boolean inMultiWindow(Activity activity)
    {
        return Build.VERSION.SDK_INT >= Build.VERSION_CODES.N && activity.isInMultiWindowMode();
    }

    /**
     * Launches the system file picker so the user can select a game archive.
     */
    private void pickGameArchive()
    {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        // .obb files have no standard MIME type, so also allow octet-stream.
        intent.putExtra(Intent.EXTRA_MIME_TYPES, new String[] {
            "application/zip",
            "application/x-zip-compressed",
            "application/octet-stream"
        });
        startActivityForResult(intent, REQUEST_LOAD_ARCHIVE);
    }

    /**
     * Launches the system file picker (multi-select) so the user can choose
     * save files to import into the game folder.
     */
    private void pickImportSaves()
    {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        // .rxdata/.rvdata files have no standard MIME type.
        intent.putExtra(Intent.EXTRA_MIME_TYPES, new String[] {
            "application/octet-stream",
            "application/x-rpgmaker"
        });
        intent.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        startActivityForResult(intent, REQUEST_IMPORT_SAVES);
    }

    /**
     * Launches the system folder picker so the user can choose where to export
     * the game's save files.
     */
    private void pickExportSaves()
    {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        startActivityForResult(intent, REQUEST_EXPORT_SAVES);
    }

    /**
     * The directories where the game may keep its save files. RPG Maker's
     * {@code save_data} writes into the game folder, but games that use
     * mkxp's {@code System.data_directory} store saves in the app's private
     * data directory instead, so both are covered.
     */
    private File[] saveRoots()
    {
        File gameFolder = new File(GAME_PATH);
        File dataDir = getFilesDir();

        if (gameFolder.equals(dataDir))
            return new File[] { gameFolder };

        return new File[] { gameFolder, dataDir };
    }

    /**
     * Copies the user-selected save documents into the game folder.
     */
    private void importSaves(Intent data)
    {
        final List<Uri> uris = new ArrayList<>();
        if (data.getClipData() != null) {
            for (int i = 0; i < data.getClipData().getItemCount(); i++) {
                Uri uri = data.getClipData().getItemAt(i).getUri();
                if (uri != null)
                    uris.add(uri);
            }
        } else if (data.getData() != null) {
            uris.add(data.getData());
        }

        if (uris.isEmpty())
            return;

        final ProgressDialog dialog = new ProgressDialog(this);
        dialog.setMessage("Importing save data\u2026");
        dialog.setCancelable(false);
        dialog.show();

        final File[] roots = saveRoots();

        new Thread(() -> {
            final int imported = SaveTransfer.importSaves(MainActivity.this, uris, roots);

            runOnUiThread(() -> {
                dialog.dismiss();

                if (imported == 0) {
                    Toast.makeText(MainActivity.this,
                        "No save files were imported", Toast.LENGTH_LONG).show();
                } else {
                    Toast.makeText(MainActivity.this,
                        "Imported " + imported + " save file" + (imported == 1 ? "" : "s"),
                        Toast.LENGTH_LONG).show();
                }
            });
        }).start();
    }

    /**
     * Copies the game's save files into the user-selected folder.
     */
    private void exportSaves(Uri treeUri)
    {
        // Keep access to the chosen folder so the exported files stay readable.
        try {
            getContentResolver().takePersistableUriPermission(treeUri,
                Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
        } catch (SecurityException e) {
            Log.w(TAG, "Could not persist access to " + treeUri, e);
        }

        final ProgressDialog dialog = new ProgressDialog(this);
        dialog.setMessage("Exporting save data\u2026");
        dialog.setCancelable(false);
        dialog.show();

        final File[] roots = saveRoots();

        new Thread(() -> {
            final int total = SaveTransfer.findSaveFiles(roots).size();
            final int exported = SaveTransfer.exportSaves(MainActivity.this, treeUri, roots);

            runOnUiThread(() -> {
                dialog.dismiss();

                if (total == 0) {
                    Toast.makeText(MainActivity.this,
                        "No save data found to export", Toast.LENGTH_LONG).show();
                } else if (exported < total) {
                    Toast.makeText(MainActivity.this,
                        "Exported " + exported + " of " + total + " save files",
                        Toast.LENGTH_LONG).show();
                } else {
                    Toast.makeText(MainActivity.this,
                        "Exported " + exported + " save file" + (exported == 1 ? "" : "s"),
                        Toast.LENGTH_LONG).show();
                }
            });
        }).start();
    }

    /**
     * Extracts the selected archive into the game folder, then starts (or
     * restarts) the native game.
     */
    private void loadGameArchive(Uri uri)
    {
        final ProgressDialog dialog = new ProgressDialog(this);
        dialog.setMessage("Extracting game archive\u2026");
        dialog.setCancelable(false);
        dialog.show();

        new Thread(() -> {
            boolean success = false;
            String error = null;

            try (InputStream in = getContentResolver().openInputStream(uri)) {
                if (in == null)
                    throw new IOException("Could not open the selected file");

                File destRoot = new File(GAME_PATH_DEFAULT);
                success = ArchiveExtractor.extract(in, destRoot, new ArchiveExtractor.ProgressListener()
                {
                    @Override
                    public void onProgress(String entryName) { }

                    @Override
                    public void onError(String message)
                    {
                        runOnUiThread(() ->
                            Toast.makeText(MainActivity.this, message, Toast.LENGTH_LONG).show());
                    }
                });
            } catch (IOException e) {
                error = e.getMessage();
            }

            final boolean ok = success;
            final String err = error;

            runOnUiThread(() -> {
                dialog.dismiss();

                if (!ok) {
                    Toast.makeText(MainActivity.this, "Failed to extract archive" +
                        (err != null ? ": " + err : ""), Toast.LENGTH_LONG).show();
                    return;
                }

                File gameFolder = findGameFolder(new File(GAME_PATH_DEFAULT));
                if (gameFolder == null) {
                    Toast.makeText(MainActivity.this,
                        "No game found in archive (missing Game.ini / game .ini)", Toast.LENGTH_LONG).show();
                    return;
                }

                GAME_PATH = gameFolder.getAbsolutePath();
                persistGamePath(GAME_PATH);
                mSideMenu.setGamePath(GAME_PATH);

                if (!mStarted) {
                    mSideMenu.close();
                    runSDLThread();
                } else {
                    // Ruby can't be re-initialized in-process, so relaunch.
                    Toast.makeText(MainActivity.this, "Game loaded, restarting\u2026",
                        Toast.LENGTH_SHORT).show();
                    restartApp();
                }
            });
        }).start();
    }

    /**
     * Searches for the directory that actually contains a game, starting from
     * {@code root} and descending into its subdirectories.
     *
     * @return the game folder, or {@code null} if none was found.
     */
    private static File findGameFolder(File root)
    {
        if (findGameIni(root) != null)
            return root;

        File[] children = root.listFiles();
        if (children != null) {
            for (File child : children) {
                if (child.isDirectory()) {
                    File found = findGameFolder(child);
                    if (found != null)
                        return found;
                }
            }
        }
        return null;
    }

    /**
     * @return true when {@code dir} looks like a game folder.
     */
    private static boolean hasGame(File dir)
    {
        return findGameIni(dir) != null;
    }

    /**
     * Locates the game's INI file inside {@code dir}.
     *
     * <p>By default mkxp-z reads {@code Game.ini}, but a game may rename its
     * executable (and therefore its {@code .ini} and {@code .rgssad} files) and
     * declare the new name via the {@code execName} option in its
     * {@code mkxp.json} (e.g. {@code "execName": "Uranium"} makes mkxp-z look
     * for {@code Uranium.ini}).</p>
     *
     * @return the game INI file, or {@code null} if {@code dir} has none.
     */
    private static File findGameIni(File dir)
    {
        if (dir == null || !dir.isDirectory())
            return null;

        File gameIni = new File(dir, "Game.ini");
        if (gameIni.isFile())
            return gameIni;

        String execName = readExecName(new File(dir, "mkxp.json"));
        if (execName != null && !execName.isEmpty()) {
            File ini = new File(dir, execName + ".ini");
            if (ini.isFile())
                return ini;
        }

        return null;
    }

    /**
     * Extracts the {@code execName} value from a game's {@code mkxp.json}.
     *
     * <p>mkxp-z's config file is JSON with {@code //} comments, so rather than
     * parsing it fully we just look for the {@code "execName": "..."} pair.</p>
     *
     * @return the configured executable name, or {@code null} if unset/unreadable.
     */
    private static String readExecName(File mkxpJson)
    {
        if (mkxpJson == null || !mkxpJson.isFile())
            return null;

        StringBuilder sb = new StringBuilder();
        try (FileInputStream in = new FileInputStream(mkxpJson)) {
            byte[] buf = new byte[4096];
            int n;
            while ((n = in.read(buf)) > 0) {
                sb.append(new String(buf, 0, n, StandardCharsets.UTF_8));
            }
        } catch (IOException e) {
            return null;
        }

        Matcher m = Pattern.compile("\"execName\"\\s*:\\s*\"([^\"]+)\"").matcher(sb.toString());
        return m.find() ? m.group(1) : null;
    }

    /**
     * Starts the game shipped in this APK. The first time (and after an
     * update) its small files are copied to the game folder; the big ones
     * stay in the APK and in the data archives, which the engine reads in
     * place. When a data archive is not installed yet the player is asked
     * for it.
     */
    private void startBundledGame()
    {
        // Saves go to Documents/ZRPGM/<package>, which takes the storage
        // permission. Asked once per run, before anything else: the answer
        // decides where the saves are read from.
        if (!mStorageAsked && !SaveSync.hasPermission(this)) {
            mStorageAsked = true;
            mAskingStorage = true;
            SaveSync.requestPermission(this);
            return;
        }

        List<String> missing = mBundle.missingData(this);
        if (!missing.isEmpty()) {
            askForData(missing.get(0));
            return;
        }

        mPreparing = true;
        final ProgressDialog dialog = new ProgressDialog(this);
        dialog.setMessage(getString(R.string.preparing_game));
        dialog.setCancelable(false);
        dialog.setProgressStyle(ProgressDialog.STYLE_HORIZONTAL);
        dialog.setIndeterminate(true);
        final Runnable showDialog = () -> { if (mPreparing) dialog.show(); };
        // An up to date game needs no copying: do not flash a dialog for it.
        mMainHandler.postDelayed(showDialog, 400);

        new Thread(() -> {
            String error = null;
            try {
                mBundle.prepare(MainActivity.this, (done, total) -> runOnUiThread(() -> {
                    dialog.setIndeterminate(false);
                    dialog.setMax(total);
                    dialog.setProgress(done);
                }));
            } catch (IOException e) {
                error = e.getMessage();
            }

            // The player's saves, in and out of the shared folder. Whatever
            // goes wrong here, the game still runs with what it has.
            if (error == null) {
                try {
                    SaveSync sync = new SaveSync(MainActivity.this, mBundle);
                    sync.begin();
                    mSaveSync = sync;
                } catch (RuntimeException e) {
                    Log.w(TAG, "Save folder: " + e);
                }
            }

            final String err = error;
            runOnUiThread(() -> {
                mPreparing = false;
                mMainHandler.removeCallbacks(showDialog);
                if (dialog.isShowing())
                    dialog.dismiss();

                if (err != null) {
                    showFatal(getString(R.string.prepare_failed, err));
                    return;
                }

                GAME_PATH = mBundle.gameDir(MainActivity.this).getAbsolutePath();
                GAME_ARCHIVES = mBundle.archives(MainActivity.this);

                // Diagnostics switch reachable from outside the app: a file
                // named zrpgm_trace.txt in the app's shared folder
                // (Android/data/<package>/files) turns on the log of every
                // exception the game's scripts raise. The game folder itself
                // is internal storage, where nobody can put a file by hand.
                File shared = getExternalFilesDir(null);
                File marker = new File(GAME_PATH, "zrpgm_trace.txt");
                try {
                    if (shared != null && new File(shared, "zrpgm_trace.txt").exists())
                        marker.createNewFile();
                    else
                        marker.delete();
                } catch (IOException | SecurityException e) {
                    Log.w(TAG, "Trace marker: " + e);
                }
                Log.i(TAG, "Game archives: " + GAME_ARCHIVES.trim().replace('\n', '|'));
                runSDLThread();
            });
        }).start();
    }

    /** Asks the player for a data archive that is not installed yet. */
    private void askForData(String name)
    {
        mPendingDataName = name;
        new android.app.AlertDialog.Builder(this)
            .setTitle(R.string.data_missing_title)
            .setMessage(getString(R.string.data_missing_message, name))
            .setCancelable(false)
            .setPositiveButton(R.string.choose_file, (d, which) -> {
                Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                intent.addCategory(Intent.CATEGORY_OPENABLE);
                intent.setType("*/*");
                startActivityForResult(intent, REQUEST_INSTALL_DATA);
            })
            .setNegativeButton(R.string.quit, (d, which) -> finish())
            .show();
    }

    /** Copies the data archive the player picked into the app's folder. */
    private void installPickedData(Uri uri)
    {
        final String name = mPendingDataName;
        final ProgressDialog dialog = new ProgressDialog(this);
        dialog.setMessage(getString(R.string.installing_data));
        dialog.setCancelable(false);
        dialog.setProgressStyle(ProgressDialog.STYLE_HORIZONTAL);
        dialog.setIndeterminate(true);
        dialog.show();

        new Thread(() -> {
            String error = null;
            long size = -1;
            try (android.content.res.AssetFileDescriptor fd = getContentResolver().openAssetFileDescriptor(uri, "r")) {
                if (fd != null)
                    size = fd.getLength();
            } catch (Exception e) {
                size = -1;
            }
            try (InputStream in = getContentResolver().openInputStream(uri)) {
                if (in == null)
                    throw new IOException("Could not open the selected file");
                mBundle.installData(MainActivity.this, name, in, size, (done, total) -> runOnUiThread(() -> {
                    dialog.setIndeterminate(false);
                    dialog.setMax(total);
                    dialog.setProgress(done);
                }));
            } catch (IOException e) {
                error = e.getMessage();
            }

            final String err = error;
            runOnUiThread(() -> {
                dialog.dismiss();
                if (err != null)
                    Toast.makeText(MainActivity.this, getString(R.string.prepare_failed, err), Toast.LENGTH_LONG).show();
                startBundledGame();
            });
        }).start();
    }

    private void showFatal(String message)
    {
        new android.app.AlertDialog.Builder(this)
            .setMessage(message)
            .setCancelable(false)
            .setPositiveButton(R.string.quit, (d, which) -> finish())
            .show();
    }

    private void persistGamePath(String path)
    {
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
            .edit()
            .putString(PREFS_GAME_PATH, path)
            .apply();
    }

    private int dpPx(int value)
    {
        return (int) (value * getResources().getDisplayMetrics().density);
    }

    /**
     * Exits the process after scheduling a fresh launch, so a newly loaded
     * game can be booted cleanly (the Ruby VM cannot be re-initialized in the
     * running process).
     */
    private void restartApp()
    {
        try {
            Intent intent = new Intent(this, MainActivity.class);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);

            int flags = PendingIntent.FLAG_ONE_SHOT;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M)
                flags |= PendingIntent.FLAG_IMMUTABLE;

            PendingIntent pendingIntent = PendingIntent.getActivity(this, 0, intent, flags);

            AlarmManager alarm = (AlarmManager) getSystemService(Context.ALARM_SERVICE);
            alarm.set(AlarmManager.RTC, System.currentTimeMillis() + 250, pendingIntent);
        } catch (Exception e) {
            Log.e(TAG, "Failed to schedule app restart", e);
        }

        System.exit(0);
    }

    private void handleEdgeSwipe(MotionEvent evt)
    {
        if (mSideMenu == null)
            return;

        int action = evt.getActionMasked();
        float density = getResources().getDisplayMetrics().density;
        float edgeWidth = 40f * density;
        float slop = 24f * density;

        if (action == MotionEvent.ACTION_DOWN) {
            if (!mSideMenu.isOpen() && evt.getX() < edgeWidth) {
                mEdgeTracking = true;
                mEdgeStartRawX = evt.getRawX();
                mSideMenu.revealHandle();
            } else {
                mEdgeTracking = false;
            }
        } else if (mEdgeTracking) {
            if (action == MotionEvent.ACTION_MOVE) {
                if (evt.getRawX() - mEdgeStartRawX > slop) {
                    mEdgeTracking = false;
                    mSideMenu.open();
                }
            } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                mEdgeTracking = false;
            }
        }
    }
}
