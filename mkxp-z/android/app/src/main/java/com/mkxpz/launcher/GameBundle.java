package com.mkxpz.launcher;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.res.AssetManager;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * A game that ships with the application.
 *
 * <p>The APK carries the game under {@code assets/game} and describes it in
 * {@code assets/zrpgm.json}. The engine reads the big files (pictures, music,
 * the RGSS archive) straight from the APK, so they are never copied; only the
 * files listed under {@code "extract"} go to the game folder on disk, because
 * that is where the game's scripts and the engine look for them with plain
 * file calls (Game.ini, loose data files) and where saves are written.</p>
 *
 * <p>A game too big for one APK keeps part of its files in data archives
 * (ZIP, stored) named under {@code "data"}. They are read in place too, from
 * the application's own data folder or from its OBB folder.</p>
 *
 * <pre>
 * { "build": "20261121-1f3a",            // changes whenever the game files change
 *   "embedded": true,                    // assets/game holds game files
 *   "extract": ["Game.ini", "Data/x"],   // copied to the game folder
 *   "dirs": ["Graphics/Pictures"],       // created empty in the game folder
 *   "data": ["game-1.zrpgmdata"],        // archives installed separately
 *   "dataSize": [1992666646] }           // and how big each one must be
 * </pre>
 */
public class GameBundle
{
    public interface Progress
    {
        void onProgress(int done, int total);
    }

    private static final String MANIFEST = "zrpgm.json";
    private static final String ASSET_ROOT = "game";
    private static final String PREFS = "zrpgm_bundle";
    private static final String PREFS_BUILD = "build";
    private static final String PREFS_PREPARED_AT = "prepared_at";
    // Copies of archive files that scripts opened with plain file calls
    // (zrpgm-win32.cpp, archiveCopyDir): a folder beside the game folder.
    private static final String COPIES_SUFFIX = ".copies";

    public final String build;
    public final boolean embedded;
    public final List<String> extract = new ArrayList<>();
    public final List<String> dirs = new ArrayList<>();
    public final List<String> data = new ArrayList<>();
    /* Size in bytes of each data archive, same order as 'data' (absent in
     * manifests that predate it). A file of another size was written for
     * another build of the game: the player updated the APK and kept the old
     * data, and running like that would mix the two. */
    private final List<Long> dataSize = new ArrayList<>();

    private GameBundle(JSONObject json) throws JSONException
    {
        build = json.optString("build", "");
        embedded = json.optBoolean("embedded", true);
        fill(extract, json.optJSONArray("extract"));
        fill(dirs, json.optJSONArray("dirs"));
        JSONArray names = json.optJSONArray("data");
        JSONArray sizes = json.optJSONArray("dataSize");
        fill(data, names);
        // only trust the sizes when no name was dropped and they pair up
        if (names != null && sizes != null && sizes.length() == names.length() && data.size() == names.length()) {
            for (int i = 0; i < sizes.length(); i++)
                dataSize.add(sizes.optLong(i, -1));
        }
    }

    private boolean isExpected(String name, File file)
    {
        if (!file.isFile())
            return false;
        int index = data.indexOf(name);
        if (index < 0 || index >= dataSize.size() || dataSize.get(index) < 0)
            return true;
        return file.length() == dataSize.get(index);
    }

    private static void fill(List<String> list, JSONArray array) throws JSONException
    {
        if (array == null)
            return;
        for (int i = 0; i < array.length(); i++) {
            String name = array.getString(i).replace('\\', '/');
            // nothing may point outside the folder it belongs to
            if (name.isEmpty() || name.startsWith("/") || name.startsWith("../") || name.contains("/../"))
                continue;
            list.add(name);
        }
    }

    /**
     * @return the game shipped in this APK, or null when it ships none (the
     * application then works as a player for games loaded by hand).
     */
    public static GameBundle read(Context context)
    {
        try (InputStream in = context.getAssets().open(MANIFEST)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buffer = new byte[8192];
            int n;
            while ((n = in.read(buffer)) > 0)
                out.write(buffer, 0, n);
            return new GameBundle(new JSONObject(new String(out.toByteArray(), StandardCharsets.UTF_8)));
        } catch (IOException | JSONException e) {
            return null;
        }
    }

    private static File base(Context context)
    {
        File dir = context.getExternalFilesDir(null);
        return dir != null ? dir : context.getFilesDir();
    }

    /**
     * Where the game runs: extracted files, saves, anything the game writes.
     * It is the application's internal storage on purpose. The engine and the
     * scripts ask this folder about every file before looking in the archives
     * (a loose file wins), and on shared storage each "is it there?" takes
     * milliseconds: with thousands of files that was a minute at every start.
     * What the game writes here is copied to a folder the player can reach
     * by SaveSync.
     */
    public File gameDir(Context context)
    {
        return new File(context.getFilesDir(), "game");
    }

    /**
     * When the shipped files were last written to the game folder (clock
     * time in milliseconds, 0 if never). A shipped file not modified since is
     * still the one that came with the game.
     */
    public long preparedAt(Context context)
    {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getLong(PREFS_PREPARED_AT, 0L);
    }

    /** Where data archives brought in by the player are kept. */
    public File dataDir(Context context)
    {
        return new File(base(context), "data");
    }

    /**
     * @return the installed data archive with this name, or null. An archive
     * left over from another build of the game does not count.
     */
    public File findData(Context context, String name)
    {
        File own = new File(dataDir(context), name);
        if (isExpected(name, own))
            return own;
        File obbDir = context.getObbDir();
        if (obbDir != null) {
            File obb = new File(obbDir, name);
            if (isExpected(name, obb))
                return obb;
        }
        return null;
    }

    /** @return names of the data archives that are not installed yet. */
    public List<String> missingData(Context context)
    {
        List<String> missing = new ArrayList<>();
        for (String name : data) {
            if (findData(context, name) == null)
                missing.add(name);
        }
        return missing;
    }

    /**
     * What the engine mounts, one archive per line (see GAME_ARCHIVES in
     * MainActivity and main.cpp).
     */
    public String archives(Context context)
    {
        StringBuilder sb = new StringBuilder();
        if (embedded)
            sb.append(context.getPackageCodePath()).append("!/assets/").append(ASSET_ROOT).append('\n');
        for (String name : data) {
            File file = findData(context, name);
            if (file != null)
                sb.append(file.getAbsolutePath()).append('\n');
        }
        return sb.toString();
    }

    /**
     * Brings the game folder up to date with this APK. Does the copying only
     * the first time and after an update (the build changed); files the game
     * created (saves, settings) are left alone.
     */
    public void prepare(Context context, Progress progress) throws IOException
    {
        File gameDir = gameDir(context);
        if (!gameDir.isDirectory() && !gameDir.mkdirs())
            throw new IOException("Could not create " + gameDir);

        SharedPreferences prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        if (!build.isEmpty() && build.equals(prefs.getString(PREFS_BUILD, null)))
            return;

        // copies made from the archives of the previous build are stale now
        deleteTree(new File(gameDir.getPath() + COPIES_SUFFIX));

        // Data archives this build does not use (the game was repacked into
        // fewer files, or into the APK alone) would only take up gigabytes.
        File[] installed = dataDir(context).listFiles();
        if (installed != null) {
            for (File file : installed) {
                String name = file.getName();
                boolean ours = name.endsWith(".zrpgmdata") || name.endsWith(".zrpgmdata.part");
                if (file.isFile() && ours && !data.contains(name))
                    file.delete();
            }
        }

        for (String dir : dirs)
            new File(gameDir, dir).mkdirs();

        AssetManager assets = context.getAssets();
        byte[] buffer = new byte[256 * 1024];
        int done = 0;
        for (String name : extract) {
            File target = new File(gameDir, name);
            File parent = target.getParentFile();
            if (parent != null && !parent.isDirectory() && !parent.mkdirs())
                throw new IOException("Could not create " + parent);
            File partial = new File(gameDir, name + ".part");
            try (InputStream in = assets.open(ASSET_ROOT + "/" + name);
                 OutputStream out = new FileOutputStream(partial)) {
                int n;
                while ((n = in.read(buffer)) > 0)
                    out.write(buffer, 0, n);
            }
            if (target.exists() && !target.delete())
                throw new IOException("Could not replace " + target);
            if (!partial.renameTo(target))
                throw new IOException("Could not write " + target);
            if (progress != null)
                progress.onProgress(++done, extract.size());
        }

        prefs.edit()
            .putString(PREFS_BUILD, build)
            .putLong(PREFS_PREPARED_AT, System.currentTimeMillis())
            .apply();
    }

    private static void deleteTree(File file)
    {
        File[] children = file.listFiles();
        if (children != null) {
            for (File child : children)
                deleteTree(child);
        }
        file.delete();
    }

    /** Copies a data archive the player picked into the application's folder. */
    public void installData(Context context, String name, InputStream in, long size, Progress progress) throws IOException
    {
        File dir = dataDir(context);
        if (!dir.isDirectory() && !dir.mkdirs())
            throw new IOException("Could not create " + dir);
        File partial = new File(dir, name + ".part");
        byte[] buffer = new byte[1024 * 1024];
        long copied = 0;
        try (OutputStream out = new FileOutputStream(partial)) {
            int n;
            while ((n = in.read(buffer)) > 0) {
                out.write(buffer, 0, n);
                copied += n;
                if (progress != null && size > 0)
                    progress.onProgress((int) (copied >> 20), (int) (size >> 20));
            }
        }
        File target = new File(dir, name);
        if (target.exists() && !target.delete())
            throw new IOException("Could not replace " + target);
        if (!partial.renameTo(target))
            throw new IOException("Could not write " + target);
    }
}
