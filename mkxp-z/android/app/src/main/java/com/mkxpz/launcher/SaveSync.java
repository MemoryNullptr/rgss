package com.mkxpz.launcher;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Environment;
import android.os.FileObserver;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Keeps what the game writes (saves, settings) in a folder the player can
 * reach with a file manager: {@code Documents/ZRPGM/<package>}, the same
 * place the packager's MV/MZ games save to. What is there outlives the
 * application, can be carried to another phone, and a save put there by hand
 * is picked up by the game.
 *
 * <p>The game itself keeps running from the application's internal storage
 * (see {@link GameBundle#gameDir}), where asking about a file costs nothing.
 * This class copies between the two folders, so no script of the game sees
 * any difference:</p>
 * <ul>
 * <li>before the game starts, what changed in the shared folder comes in and
 * what the game wrote and was not copied yet goes out;</li>
 * <li>while the game runs, each file it finishes writing goes out at once
 * and each file it deletes is deleted there too;</li>
 * <li>when the application leaves the screen, one more pass picks up
 * anything that produced no event (a file the game keeps open).</li>
 * </ul>
 *
 * <p>Which files are the player's: everything in the game folder that did
 * not ship with the game, plus the shipped files the game rewrote. The
 * pictures and sounds scripts open with plain file calls are copied out of
 * the archives to another folder (zrpgm-win32.cpp, archiveCopyDir) exactly
 * so that they never show up here.</p>
 *
 * <p>Without the storage permission nothing is lost: the files stay in the
 * game folder and go out the first time the permission is there.</p>
 */
public class SaveSync
{
    private static final String TAG = "mkxp-z[SaveSync]";

    public static final int REQUEST_STORAGE = 301;

    private static final String INDEX = "save-sync.json";
    private static final String PARTIAL = ".zsync";
    private static final String PROBE = ".zrpgm-probe";
    // A file this big is not a save; copying it at every change would hurt.
    private static final long MAX_FILE = 512L * 1024 * 1024;

    private static final int IN_ISDIR = 0x40000000;
    private static final int EVENTS = FileObserver.CLOSE_WRITE | FileObserver.MOVED_TO
        | FileObserver.MOVED_FROM | FileObserver.DELETE | FileObserver.CREATE;

    private final Context context;
    private final File gameDir;
    private final File sharedDir;
    private final File indexFile;
    private final Set<String> shipped = new HashSet<>();
    private final long shippedAt;

    // name -> size and time of the game's file, size and time of the shared
    // one, as they were when the two were last made equal
    private final Map<String, long[]> index = new HashMap<>();
    // FileObserver stops when collected: the map is what keeps them alive
    private final Map<String, FileObserver> observers = new HashMap<>();
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private boolean usable = false;

    public SaveSync(Context context, GameBundle bundle)
    {
        this.context = context.getApplicationContext();
        gameDir = bundle.gameDir(context);
        sharedDir = sharedDir(context);
        indexFile = new File(context.getFilesDir(), INDEX);
        shipped.addAll(bundle.extract);
        shippedAt = bundle.preparedAt(context);
    }

    /** The folder the player sees: Documents/ZRPGM/&lt;package&gt;. */
    public static File sharedDir(Context context)
    {
        File documents = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOCUMENTS);
        return new File(documents, "ZRPGM/" + context.getPackageName());
    }

    public static boolean hasPermission(Context context)
    {
        return Build.VERSION.SDK_INT < 23
            || context.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED;
    }

    /** Asks for the storage permission; the answer comes with REQUEST_STORAGE. */
    public static void requestPermission(Activity activity)
    {
        if (Build.VERSION.SDK_INT >= 23) {
            activity.requestPermissions(new String[] {
                Manifest.permission.WRITE_EXTERNAL_STORAGE,
                Manifest.permission.READ_EXTERNAL_STORAGE
            }, REQUEST_STORAGE);
        }
    }

    /**
     * Makes the two folders agree and starts following what the game writes.
     * Call it with the game folder ready and before the game starts.
     *
     * @return false when the shared folder cannot be used (no permission, no
     * shared storage); the game then simply keeps its files to itself.
     */
    public synchronized boolean begin()
    {
        usable = openShared();
        if (!usable) {
            Log.i(TAG, "Shared folder not available; saves stay inside the application");
            return false;
        }

        loadIndex();
        int[] moved = reconcile();
        saveIndex();
        watchTree(gameDir, "");
        Log.i(TAG, "Saves in " + sharedDir + " (" + moved[0] + " brought in, " + moved[1]
            + " sent out, watching " + observers.size() + " folders)");
        return true;
    }

    /** Sends out whatever changed and was not sent yet. Returns at once. */
    public void flush()
    {
        worker.execute(this::sendPending);
    }

    private boolean openShared()
    {
        if (!hasPermission(context))
            return false;
        if (!sharedDir.isDirectory() && !sharedDir.mkdirs())
            return false;
        File probe = new File(sharedDir, PROBE);
        try {
            new FileOutputStream(probe).close();
        } catch (IOException e) {
            return false;
        }
        probe.delete();
        return true;
    }

    // ------------------------------------------------------------------
    // The two folders
    // ------------------------------------------------------------------

    private static boolean skip(String name)
    {
        return name.endsWith(PARTIAL) || name.endsWith(".part") || name.equals(PROBE)
            || name.equals("zrpgm_trace.txt");
    }

    private static void list(File dir, String prefix, Set<String> out)
    {
        File[] children = dir.listFiles();
        if (children == null)
            return;
        for (File child : children) {
            String name = child.getName();
            if (skip(name))
                continue;
            if (child.isDirectory())
                list(child, prefix + name + "/", out);
            else if (child.isFile())
                out.add(prefix + name);
        }
    }

    /** A shipped file exactly as the application wrote it when it was installed. */
    private boolean untouched(String name, File mine)
    {
        return shipped.contains(name) && mine.lastModified() <= shippedAt;
    }

    /** @return how many files came in and how many went out */
    private int[] reconcile()
    {
        Set<String> names = new TreeSet<>();
        list(gameDir, "", names);
        list(sharedDir, "", names);

        int in = 0, out = 0;
        for (String name : names) {
            File mine = new File(gameDir, name);
            File theirs = new File(sharedDir, name);
            boolean hasMine = mine.isFile(), hasTheirs = theirs.isFile();
            long[] last = index.get(name);
            boolean untouched = hasMine && untouched(name, mine);

            boolean bringIn = false, sendOut = false;
            if (hasMine && hasTheirs) {
                if (last != null) {
                    boolean theirsChanged = theirs.length() != last[2] || theirs.lastModified() != last[3];
                    boolean mineChanged = mine.length() != last[0] || mine.lastModified() != last[1];
                    // The shared folder is the one a person edits: it wins.
                    // An untouched shipped file that "changed" is an update of
                    // the game writing its own copy over the player's.
                    if (theirsChanged || (mineChanged && untouched))
                        bringIn = true;
                    else if (mineChanged)
                        sendOut = true;
                } else if (untouched) {
                    bringIn = true;
                } else if (sameContent(mine, theirs)) {
                    remember(name, mine, theirs);
                } else if (theirs.lastModified() >= mine.lastModified()) {
                    bringIn = true;
                } else {
                    sendOut = true;
                }
            } else if (hasTheirs) {
                bringIn = true;
            } else if (hasMine && !untouched) {
                sendOut = true;
            }

            if (bringIn && copy(theirs, mine)) {
                remember(name, mine, theirs);
                in++;
            } else if (sendOut && send(name)) {
                out++;
            }
        }

        for (Iterator<String> it = index.keySet().iterator(); it.hasNext();) {
            String name = it.next();
            if (!new File(gameDir, name).isFile() && !new File(sharedDir, name).isFile())
                it.remove();
        }
        return new int[] { in, out };
    }

    private void remember(String name, File mine, File theirs)
    {
        index.put(name, new long[] { mine.length(), mine.lastModified(), theirs.length(), theirs.lastModified() });
    }

    private boolean send(String name)
    {
        File mine = new File(gameDir, name);
        File theirs = new File(sharedDir, name);
        if (!mine.isFile())
            return false;
        // taken before the copy: a file that changes meanwhile differs from
        // what is remembered and goes out again
        long size = mine.length(), time = mine.lastModified();
        if (!copy(mine, theirs))
            return false;
        index.put(name, new long[] { size, time, theirs.length(), theirs.lastModified() });
        return true;
    }

    private synchronized void sendPending()
    {
        if (!usable)
            return;
        Set<String> names = new TreeSet<>();
        list(gameDir, "", names);
        boolean changed = false;
        for (String name : names) {
            File mine = new File(gameDir, name);
            long[] last = index.get(name);
            boolean pending = last != null
                ? mine.length() != last[0] || mine.lastModified() != last[1]
                : !untouched(name, mine);
            if (pending && send(name))
                changed = true;
        }
        if (changed)
            saveIndex();
    }

    private static boolean copy(File from, File to)
    {
        if (from.length() > MAX_FILE) {
            Log.w(TAG, "Too big to keep a copy of: " + from.getName());
            return false;
        }
        File parent = to.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
            Log.w(TAG, "Could not create " + parent);
            return false;
        }
        File partial = new File(to.getPath() + PARTIAL);
        try (InputStream in = new FileInputStream(from);
             OutputStream out = new FileOutputStream(partial)) {
            byte[] buffer = new byte[64 * 1024];
            int n;
            while ((n = in.read(buffer)) > 0)
                out.write(buffer, 0, n);
        } catch (IOException e) {
            Log.w(TAG, "Could not copy " + from + ": " + e.getMessage());
            partial.delete();
            return false;
        }
        if (!partial.renameTo(to)) {
            // some shared storage will not rename over a file that is there
            if (!to.delete() || !partial.renameTo(to)) {
                Log.w(TAG, "Could not write " + to);
                partial.delete();
                return false;
            }
        }
        return true;
    }

    private static boolean sameContent(File a, File b)
    {
        if (a.length() != b.length() || a.length() > MAX_FILE)
            return false;
        try (InputStream x = new FileInputStream(a); InputStream y = new FileInputStream(b)) {
            byte[] p = new byte[64 * 1024], q = new byte[64 * 1024];
            while (true) {
                int n = readFully(x, p), m = readFully(y, q);
                if (n != m)
                    return false;
                if (n == 0)
                    return true;
                if (!Arrays.equals(n == p.length ? p : Arrays.copyOf(p, n), m == q.length ? q : Arrays.copyOf(q, m)))
                    return false;
            }
        } catch (IOException e) {
            return false;
        }
    }

    private static int readFully(InputStream in, byte[] buffer) throws IOException
    {
        int total = 0;
        while (total < buffer.length) {
            int n = in.read(buffer, total, buffer.length - total);
            if (n <= 0)
                break;
            total += n;
        }
        return total;
    }

    // ------------------------------------------------------------------
    // Following the game while it runs
    // ------------------------------------------------------------------

    private void watchTree(File dir, String prefix)
    {
        watch(dir, prefix);
        File[] children = dir.listFiles();
        if (children == null)
            return;
        for (File child : children) {
            if (child.isDirectory())
                watchTree(child, prefix + child.getName() + "/");
        }
    }

    @SuppressWarnings("deprecation")
    private void watch(File dir, final String prefix)
    {
        if (observers.containsKey(prefix))
            return;
        FileObserver observer = new FileObserver(dir.getAbsolutePath(), EVENTS) {
            @Override
            public void onEvent(int event, String name)
            {
                if (name == null || skip(name))
                    return;
                final boolean isDir = (event & IN_ISDIR) != 0;
                final int what = event & FileObserver.ALL_EVENTS;
                final String path = prefix + name;
                worker.execute(() -> handle(what, isDir, path));
            }
        };
        observer.startWatching();
        observers.put(prefix, observer);
    }

    private synchronized void handle(int what, boolean isDir, String name)
    {
        if (!usable)
            return;
        File mine = new File(gameDir, name);

        if (isDir) {
            // a folder the game just made: follow it, and send what got in
            // before it was being followed
            if ((what & (FileObserver.CREATE | FileObserver.MOVED_TO)) != 0 && mine.isDirectory()) {
                watchTree(mine, name + "/");
                Set<String> inside = new TreeSet<>();
                list(mine, name + "/", inside);
                boolean changed = false;
                for (String each : inside)
                    changed |= send(each);
                if (changed)
                    saveIndex();
            }
            return;
        }

        if ((what & (FileObserver.CLOSE_WRITE | FileObserver.MOVED_TO)) != 0) {
            if (send(name))
                saveIndex();
        } else if ((what & (FileObserver.DELETE | FileObserver.MOVED_FROM)) != 0) {
            // deleted by the game (or renamed away): gone for the player too
            if (!mine.exists()) {
                File theirs = new File(sharedDir, name);
                boolean had = index.remove(name) != null;
                if (theirs.isFile() && theirs.delete() || had)
                    saveIndex();
            }
        }
    }

    // ------------------------------------------------------------------
    // What was copied, kept between runs
    // ------------------------------------------------------------------

    private void loadIndex()
    {
        index.clear();
        if (!indexFile.isFile())
            return;
        try (InputStream in = new FileInputStream(indexFile)) {
            ByteArrayOutputStream bytes = new ByteArrayOutputStream();
            byte[] buffer = new byte[8192];
            int n;
            while ((n = in.read(buffer)) > 0)
                bytes.write(buffer, 0, n);
            JSONObject files = new JSONObject(new String(bytes.toByteArray(), StandardCharsets.UTF_8)).getJSONObject("files");
            for (Iterator<String> it = files.keys(); it.hasNext();) {
                String name = it.next();
                JSONArray values = files.getJSONArray(name);
                if (values.length() == 4)
                    index.put(name, new long[] { values.getLong(0), values.getLong(1), values.getLong(2), values.getLong(3) });
            }
        } catch (IOException | JSONException e) {
            // Without it every file is compared by content once: slower, not wrong.
            Log.w(TAG, "Could not read " + indexFile + ": " + e.getMessage());
            index.clear();
        }
    }

    private void saveIndex()
    {
        try {
            JSONObject files = new JSONObject();
            for (Map.Entry<String, long[]> entry : index.entrySet()) {
                JSONArray values = new JSONArray();
                for (long value : entry.getValue())
                    values.put(value);
                files.put(entry.getKey(), values);
            }
            JSONObject root = new JSONObject();
            root.put("version", 1);
            root.put("files", files);

            File partial = new File(indexFile.getPath() + PARTIAL);
            try (OutputStream out = new FileOutputStream(partial)) {
                out.write(root.toString().getBytes(StandardCharsets.UTF_8));
            }
            if (!partial.renameTo(indexFile))
                partial.delete();
        } catch (IOException | JSONException e) {
            Log.w(TAG, "Could not write " + indexFile + ": " + e.getMessage());
        }
    }
}
