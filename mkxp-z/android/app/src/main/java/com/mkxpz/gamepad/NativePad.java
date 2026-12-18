package com.mkxpz.gamepad;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.res.AssetManager;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.BlurMaskFilter;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.RectF;
import android.graphics.Region;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.util.Base64;
import android.util.Log;
import android.util.SparseArray;
import android.util.SparseIntArray;
import android.util.TypedValue;
import android.view.DisplayCutout;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;
import org.libsdl.app.SDLActivity;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * On-screen controls laid out by a profile shipped in the APK
 * ({@code assets/pad.json}).
 *
 * <p>The profile is the one the packager's controls editor saves, and this
 * class draws and behaves like the web overlay the same editor drives in web
 * games (pad_overlay.js), so that one profile gives the same controls in both:
 * </p>
 *
 * <pre>
 * { "enabled": true, "opacity": 0.45, "accent": "#5fdde5", "playerKeys": 3,
 *   "dpad":    { "show": true, "cx": 8, "cy": 76, "w": 24, "h": 24, "bgImg": ..., "nubImg": ... },
 *   "buttons": [ { "label": "OK", "code": 90, "cx": 92, "cy": 80, "w": 16, "h": 16,
 *                  "shape": "round" | "square", "img": ..., "imgDown": ..., "show": true,
 *                  "role": "gear" | "toggle" | "image" } ] }
 * </pre>
 *
 * <p>Positions (cx, cy) are the centre in percent of the screen; sizes (w, h,
 * or the older r = half of both) are in hundredths of the screen's smaller
 * side; "code" is a browser key code (90 = Z); pictures are data URIs. A
 * "gear" button opens the settings panel, a "toggle" button hides the
 * controls, an "image" is decoration. The player's choices (keys, hidden
 * buttons, opacity, extra keys) are kept per game.</p>
 *
 * <p>Fingers that land on no control are handed to the engine, which also
 * turns them into mouse input.</p>
 */
public class NativePad extends FrameLayout
{
    private static final String TAG = "mkxp-z[Pad]";
    private static final String ASSET = "pad.json";
    private static final String PREFS = "zrpgm_pad";
    // names of what is remembered, same as the web overlay's
    private static final String PK = "zrpgm_pkeys", BM = "zrpgm_btnmap", VIS = "zrpgm_btnvis", OPA = "zrpgm_padopacity";

    private static final int PANEL_COLOR = Color.argb(235, 19, 26, 36); // rgba(19,26,36,0.92)
    private static final int INK = 0xFF06181B;

    /* ---- the profile ---- */

    private static class Item
    {
        int index;          // position in the profile's list (what the player's choices are keyed by)
        String label = "";
        int code;
        float cx, cy, w, h;
        boolean square;
        boolean show = true;
        String role;        // null, "gear", "toggle", "image"
        Bitmap img, imgDown;
    }

    private int mAccent = 0xFF5FDDE5;
    private float mBase = 0.45f;        // "opacity" of the profile: how solid the drawn shapes are
    private int mExtraCount = 3;
    private boolean mEnabled = true;
    private Item mDpad;                  // null = no d-pad
    private Bitmap mDpadBg, mDpadNub;
    private final List<Item> mButtons = new ArrayList<>();

    /* ---- what the player changed (kept per game) ---- */

    private final SharedPreferences mPrefs;
    private float mOpacity = 1f;                         // multiplier chosen in the panel
    private JSONObject mKeyOf = new JSONObject();        // button index -> key code
    private JSONObject mVisible = new JSONObject();      // button index or "dpad" -> false when hidden
    private JSONArray mExtraKeys = new JSONArray();      // key code of each extra button, 0 = none

    /* ---- screen ---- */

    private final Activity mActivity;
    private final PadView mView;
    private View mPanel;
    private float mDp = 1f;             // one CSS pixel
    private float mVmin = 1f;           // one hundredth of the smaller side
    private boolean mHidden = false;    // the toggle button

    /** @return true when the APK ships a controls profile. */
    public static boolean isAvailable(AssetManager assets)
    {
        try (InputStream in = assets.open(ASSET)) {
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    /** @return the controls, or null when the profile cannot be read. */
    public static NativePad create(Activity activity)
    {
        try (InputStream in = activity.getAssets().open(ASSET)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buffer = new byte[65536];
            int n;
            while ((n = in.read(buffer)) > 0)
                out.write(buffer, 0, n);
            return new NativePad(activity, new JSONObject(new String(out.toByteArray(), StandardCharsets.UTF_8)));
        } catch (IOException | JSONException | RuntimeException e) {
            Log.w(TAG, "Controls profile not usable: " + e);
            return null;
        }
    }

    private NativePad(Activity activity, JSONObject cfg)
    {
        super(activity);
        mActivity = activity;
        mDp = activity.getResources().getDisplayMetrics().density;
        mPrefs = activity.getSharedPreferences(PREFS, Context.MODE_PRIVATE);

        mEnabled = cfg.optBoolean("enabled", true);
        mAccent = parseColor(cfg.optString("accent", ""), mAccent);
        mBase = (float) cfg.optDouble("opacity", 0.45);
        mExtraCount = cfg.optInt("playerKeys", 3);

        JSONObject d = cfg.optJSONObject("dpad");
        if (d != null && d.optBoolean("show", true)) {
            mDpad = readItem(d, -1);
            mDpadBg = decodeImage(d.optString("bgImg", null));
            mDpadNub = decodeImage(d.optString("nubImg", null));
        }
        JSONArray buttons = cfg.optJSONArray("buttons");
        for (int i = 0; buttons != null && i < buttons.length(); i++) {
            JSONObject b = buttons.optJSONObject(i);
            if (b != null)
                mButtons.add(readItem(b, i));
        }

        loadChoices();

        mView = new PadView(activity);
        addView(mView, new LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT));
        setClipChildren(false);
    }

    private static Item readItem(JSONObject o, int index)
    {
        Item it = new Item();
        it.index = index;
        it.label = o.optString("label", "");
        it.code = o.optInt("code", 0);
        it.cx = (float) o.optDouble("cx", 50);
        it.cy = (float) o.optDouble("cy", 50);
        // w/h, or twice the radius of older profiles
        float r = (float) o.optDouble("r", 7);
        it.w = o.has("w") ? (float) o.optDouble("w", r * 2) : r * 2;
        it.h = o.has("h") ? (float) o.optDouble("h", r * 2) : r * 2;
        it.square = "square".equals(o.optString("shape", ""));
        it.show = o.optBoolean("show", true);
        it.role = o.has("role") ? o.optString("role", null) : null;
        it.img = decodeImage(o.optString("img", null));
        it.imgDown = decodeImage(o.optString("imgDown", null));
        return it;
    }

    /** "data:image/png;base64,...." -> picture, or null. */
    private static Bitmap decodeImage(String dataUri)
    {
        if (dataUri == null || dataUri.isEmpty() || "null".equals(dataUri))
            return null;
        int comma = dataUri.indexOf(',');
        if (!dataUri.startsWith("data:") || comma < 0)
            return null;
        try {
            byte[] bytes = Base64.decode(dataUri.substring(comma + 1), Base64.DEFAULT);
            return BitmapFactory.decodeByteArray(bytes, 0, bytes.length);
        } catch (RuntimeException e) {
            return null;
        }
    }

    private static int parseColor(String text, int fallback)
    {
        try {
            String s = text.trim();
            if (s.matches("#[0-9a-fA-F]{3}"))
                s = "#" + s.charAt(1) + s.charAt(1) + s.charAt(2) + s.charAt(2) + s.charAt(3) + s.charAt(3);
            if (s.matches("#[0-9a-fA-F]{6}"))
                return Color.parseColor(s);
        } catch (RuntimeException ignored) {
        }
        return fallback;
    }

    /* The web overlay is drawn with the system's plain sans-serif, Roboto. An
     * application's default font is something else on phones whose maker
     * replaced it, so ask for Roboto by its file. */
    private static Typeface sRegular, sBold;

    private static Typeface face(boolean bold)
    {
        if (sRegular == null) {
            Typeface base = null;
            try {
                java.io.File file = new java.io.File("/system/fonts/Roboto-Regular.ttf");
                if (file.isFile())
                    base = Typeface.createFromFile(file);
            } catch (RuntimeException ignored) {
            }
            if (base == null)
                base = Typeface.create("sans-serif", Typeface.NORMAL);
            sRegular = base;
            // Bold: older systems ship it as a file of its own; newer ones ship
            // one Roboto of variable weight and the weight has to be asked for.
            Typeface heavy = null;
            try {
                java.io.File boldFile = new java.io.File("/system/fonts/Roboto-Bold.ttf");
                java.io.File variable = new java.io.File("/system/fonts/Roboto-Regular.ttf");
                if (boldFile.isFile())
                    heavy = Typeface.createFromFile(boldFile);
                else if (variable.isFile() && Build.VERSION.SDK_INT >= 26)
                    heavy = new Typeface.Builder(variable).setFontVariationSettings("'wght' 700").build();
            } catch (RuntimeException ignored) {
            }
            sBold = heavy != null ? heavy : Typeface.create(base, Typeface.BOLD);
        }
        return bold ? sBold : sRegular;
    }

    private int accent(int alpha)
    {
        return Color.argb(alpha, Color.red(mAccent), Color.green(mAccent), Color.blue(mAccent));
    }

    /* ------------------------------------------------------------------
     * The player's choices
     * ---------------------------------------------------------------- */

    private void loadChoices()
    {
        try {
            mExtraKeys = new JSONArray(mPrefs.getString(PK, "[]"));
        } catch (JSONException e) {
            mExtraKeys = new JSONArray();
        }
        try {
            mKeyOf = new JSONObject(mPrefs.getString(BM, "{}"));
        } catch (JSONException e) {
            mKeyOf = new JSONObject();
        }
        try {
            mVisible = new JSONObject(mPrefs.getString(VIS, "{}"));
        } catch (JSONException e) {
            mVisible = new JSONObject();
        }
        float v = mPrefs.getFloat(OPA, 1f);
        mOpacity = (v >= 0.1f && v <= 1f) ? v : 1f;
    }

    private void saveChoices()
    {
        mPrefs.edit()
            .putString(PK, mExtraKeys.toString())
            .putString(BM, mKeyOf.toString())
            .putString(VIS, mVisible.toString())
            .putFloat(OPA, mOpacity)
            .apply();
    }

    private boolean chosenVisible(String key)
    {
        return mVisible.optBoolean(key, true);
    }

    private int keyOf(Item it)
    {
        return mKeyOf.optInt(String.valueOf(it.index), it.code);
    }

    /* ------------------------------------------------------------------
     * Keys
     * ---------------------------------------------------------------- */

    /* What the panel offers, in the overlay's order. */
    private static final String[] KEY_NAMES;
    private static final int[] KEY_CODES;

    static {
        List<String> names = new ArrayList<>();
        List<Integer> codes = new ArrayList<>();
        String[] fixedNames = {"—", "Z · OK", "X · Voltar", "Enter", "Espaço", "Shift", "Esc", "Tab", "Ctrl",
                               "↑", "↓", "←", "→", "Page Up", "Page Down"};
        int[] fixedCodes = {0, 90, 88, 13, 32, 16, 27, 9, 17, 38, 40, 37, 39, 33, 34};
        for (int i = 0; i < fixedNames.length; i++) {
            names.add(fixedNames[i]);
            codes.add(fixedCodes[i]);
        }
        for (int c = 65; c <= 90; c++) {
            names.add("Tecla " + (char) c);
            codes.add(c);
        }
        for (int c = 48; c <= 57; c++) {
            names.add("Tecla " + (char) c);
            codes.add(c);
        }
        KEY_NAMES = names.toArray(new String[0]);
        KEY_CODES = new int[codes.size()];
        for (int i = 0; i < KEY_CODES.length; i++)
            KEY_CODES[i] = codes.get(i);
    }

    /* A list shows the LAST entry with the code as the chosen one (90 is both
     * "Z · OK" and "Tecla Z": the list says "Tecla Z"). */
    private static int keyPosition(int code)
    {
        for (int i = KEY_CODES.length - 1; i >= 0; i--)
            if (KEY_CODES[i] == code)
                return i;
        return 0;
    }

    /* What an extra button shows: the first name of the key, without the part
     * before " · " and without "Tecla ". */
    private static String keyLabel(int code)
    {
        for (int i = 0; i < KEY_CODES.length; i++) {
            if (KEY_CODES[i] == code) {
                String n = KEY_NAMES[i];
                int dot = n.lastIndexOf("· ");
                if (dot >= 0)
                    n = n.substring(dot + 2);
                return n.startsWith("Tecla ") ? n.substring(6) : n;
            }
        }
        return String.valueOf((char) code);
    }

    /* Browser key code -> Android key code. */
    private static final SparseIntArray KEYS = new SparseIntArray();

    static {
        KEYS.put(8, KeyEvent.KEYCODE_DEL);
        KEYS.put(9, KeyEvent.KEYCODE_TAB);
        KEYS.put(13, KeyEvent.KEYCODE_ENTER);
        KEYS.put(16, KeyEvent.KEYCODE_SHIFT_LEFT);
        KEYS.put(17, KeyEvent.KEYCODE_CTRL_LEFT);
        KEYS.put(18, KeyEvent.KEYCODE_ALT_LEFT);
        KEYS.put(27, KeyEvent.KEYCODE_ESCAPE);
        KEYS.put(32, KeyEvent.KEYCODE_SPACE);
        KEYS.put(33, KeyEvent.KEYCODE_PAGE_UP);
        KEYS.put(34, KeyEvent.KEYCODE_PAGE_DOWN);
        KEYS.put(35, KeyEvent.KEYCODE_MOVE_END);
        KEYS.put(36, KeyEvent.KEYCODE_MOVE_HOME);
        KEYS.put(37, KeyEvent.KEYCODE_DPAD_LEFT);
        KEYS.put(38, KeyEvent.KEYCODE_DPAD_UP);
        KEYS.put(39, KeyEvent.KEYCODE_DPAD_RIGHT);
        KEYS.put(40, KeyEvent.KEYCODE_DPAD_DOWN);
        KEYS.put(45, KeyEvent.KEYCODE_INSERT);
        KEYS.put(46, KeyEvent.KEYCODE_FORWARD_DEL);
        for (int c = 48; c <= 57; c++)
            KEYS.put(c, KeyEvent.KEYCODE_0 + (c - 48));
        for (int c = 65; c <= 90; c++)
            KEYS.put(c, KeyEvent.KEYCODE_A + (c - 65));
        for (int c = 96; c <= 105; c++)
            KEYS.put(c, KeyEvent.KEYCODE_NUMPAD_0 + (c - 96));
        for (int c = 112; c <= 123; c++)
            KEYS.put(c, KeyEvent.KEYCODE_F1 + (c - 112));
    }

    private static void sendKey(int code, boolean down)
    {
        int key = KEYS.get(code, 0);
        if (key == 0)
            return;
        if (down)
            SDLActivity.onNativeKeyDown(key);
        else
            SDLActivity.onNativeKeyUp(key);
    }

    /* ------------------------------------------------------------------
     * Drawing
     *
     * Every control is painted once into a picture of its own (resting and
     * pressed), soft shadows included; the screen then only places those
     * pictures, which costs nothing while the game runs.
     * ---------------------------------------------------------------- */

    /** One control on screen. */
    private class Control
    {
        Item item;
        int kind;                   // BUTTON, SYSTEM, DECOR, EXTRA
        int code;                   // key it sends (BUTTON, EXTRA)
        Runnable action;            // what it does (SYSTEM)
        float cx, cy, w, h;         // centre and size in pixels, border included
        float radius;               // corner radius in pixels (half the size = round)
        float labelSize;            // text size in pixels
        Bitmap rest, pressed;       // painted pictures, with 'margin' of room around the control
        boolean down;
        long lastTap;
        boolean always;             // stays when the toggle hides the controls
    }

    private static final int BUTTON = 0, SYSTEM = 1, DECOR = 2, EXTRA = 3;

    private final List<Control> mControls = new ArrayList<>();
    private float mMargin;                       // room around a control's picture for its shadow
    private Bitmap mDpadPicture, mNubPicture;
    private float mDpadCx, mDpadCy, mDpadW, mDpadH;       // border included
    private float mDpadInnerW, mDpadInnerH;               // without the border: what the nub is measured against
    private float mNubDx, mNubDy;                // where the finger pulled the nub, -1..1
    private final boolean[] mDirection = new boolean[4];   // left, up, right, down
    private static final int[] DIRECTION_CODES = {37, 38, 39, 40};

    private static BlurMaskFilter blur(float cssBlur)
    {
        // CSS blur radius B is a Gaussian of sigma B/2; BlurMaskFilter's radius r gives sigma 0.57735 r + 0.5
        float r = Math.max(0.1f, (cssBlur / 2f - 0.5f) / 0.57735f);
        return new BlurMaskFilter(r, BlurMaskFilter.Blur.NORMAL);
    }

    private static Path shape(float left, float top, float w, float h, float radius)
    {
        Path p = new Path();
        RectF r = new RectF(left, top, left + w, top + h);
        if (radius * 2 >= Math.min(w, h) - 0.01f && radius * 2 >= Math.max(w, h) - 0.01f)
            p.addOval(r, Path.Direction.CW);
        else if (radius * 2 >= Math.min(w, h) - 0.01f)
            p.addOval(r, Path.Direction.CW);   // 50% corners on a box that is not square: an ellipse
        else
            p.addRoundRect(r, radius, radius, Path.Direction.CW);
        return p;
    }

    @SuppressWarnings("deprecation")
    private static void clipOutside(Canvas c, Path p)
    {
        if (Build.VERSION.SDK_INT >= 26)
            c.clipOutPath(p);
        else
            c.clipPath(p, Region.Op.DIFFERENCE);
    }

    /** A shadow that falls outside the shape only, as a box-shadow does. */
    private void dropShadow(Canvas c, Path p, float dx, float dy, float cssBlur, int color)
    {
        Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        paint.setColor(color);
        paint.setMaskFilter(blur(cssBlur * mDp));
        c.save();
        clipOutside(c, p);
        c.translate(dx * mDp, dy * mDp);
        c.drawPath(p, paint);
        c.restore();
    }

    /** A soft edge inside the shape ("inset" shadow). */
    private void innerShadow(Canvas c, Path p, RectF bounds, float dy, float cssBlur, int color)
    {
        Path ring = new Path();
        float grow = (cssBlur + Math.abs(dy) + 4) * mDp * 2;
        ring.addRect(bounds.left - grow, bounds.top - grow, bounds.right + grow, bounds.bottom + grow, Path.Direction.CW);
        Path hole = new Path(p);
        hole.offset(0, dy * mDp);
        ring.addPath(hole);
        ring.setFillType(Path.FillType.EVEN_ODD);
        Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        paint.setColor(color);
        paint.setMaskFilter(blur(cssBlur * mDp));
        c.save();
        c.clipPath(p);
        c.drawPath(ring, paint);
        c.restore();
    }

    /** Fits a picture inside a box, keeping its proportions, centred. */
    private static void drawContained(Canvas c, Bitmap bmp, float left, float top, float w, float h)
    {
        if (bmp == null || bmp.getWidth() <= 0 || bmp.getHeight() <= 0)
            return;
        float scale = Math.min(w / bmp.getWidth(), h / bmp.getHeight());
        float bw = bmp.getWidth() * scale, bh = bmp.getHeight() * scale;
        RectF dst = new RectF(left + (w - bw) / 2, top + (h - bh) / 2, left + (w + bw) / 2, top + (h + bh) / 2);
        Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        c.drawBitmap(bmp, null, dst, paint);
    }

    private int solid(float extra)
    {
        return Math.round(255 * Math.max(0f, Math.min(1f, mBase + extra)));
    }

    /** Paints a button (or system button, or decoration) resting or pressed. */
    private Bitmap paintButton(Control k, boolean pressed)
    {
        int bw = (int) Math.ceil(k.w + mMargin * 2), bh = (int) Math.ceil(k.h + mMargin * 2);
        Bitmap bmp = Bitmap.createBitmap(Math.max(1, bw), Math.max(1, bh), Bitmap.Config.ARGB_8888);
        Canvas c = new Canvas(bmp);
        float left = mMargin, top = mMargin;
        RectF box = new RectF(left, top, left + k.w, top + k.h);
        Path p = shape(left, top, k.w, k.h, k.radius);
        Bitmap img = k.item != null ? k.item.img : null;
        Bitmap imgDown = k.item != null ? k.item.imgDown : null;
        boolean fixedCorner = k.kind == SYSTEM && k.item == null;

        if (fixedCorner) {
            // the two corners a profile without system buttons gets
            dropShadow(c, p, 0, 3, 10, Color.argb(128, 0, 0, 0));
            Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
            fill.setColor(PANEL_COLOR);
            c.drawPath(p, fill);
            Paint line = new Paint(Paint.ANTI_ALIAS_FLAG);
            line.setStyle(Paint.Style.STROKE);
            line.setStrokeWidth(mDp);
            line.setColor(accent(0x66));
            c.drawPath(shape(left + mDp / 2, top + mDp / 2, k.w - mDp, k.h - mDp, k.radius), line);
            drawLabel(c, k.code == 0 ? "⚙︎" : "☰︎", box, 4.6f * mVmin, mAccent, false, false);
            return bmp;
        }

        if (pressed)
            dropShadow(c, p, 0, 0, 14, mAccent);
        dropShadow(c, p, 0, 4, 12, Color.argb(128, 0, 0, 0));

        if (img != null) {
            drawContained(c, pressed && imgDown != null ? imgDown : img, left, top, k.w, k.h);
            if (!pressed)
                innerShadow(c, p, box, 1, 2, Color.argb(20, 255, 255, 255));
            return bmp;
        }

        Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
        fill.setColor(pressed ? mAccent : Color.argb(solid(0.35f), 19, 26, 36));
        c.drawPath(p, fill);
        if (!pressed)
            innerShadow(c, p, box, 1, 2, Color.argb(20, 255, 255, 255));
        Paint line = new Paint(Paint.ANTI_ALIAS_FLAG);
        line.setStyle(Paint.Style.STROKE);
        float bwid = 1.5f * mDp;
        line.setStrokeWidth(bwid);
        line.setColor(mAccent);
        c.drawPath(shape(left + bwid / 2, top + bwid / 2, k.w - bwid, k.h - bwid, Math.max(0, k.radius - bwid / 2)), line);

        String label = k.kind == EXTRA ? keyLabel(k.code) : (k.item != null ? k.item.label : "");
        if (k.kind == SYSTEM && label != null && label.length() == 1 && (label.charAt(0) == '⚙' || label.charAt(0) == '☰'))
            label = label + "︎";   // as a text sign, not as a colour emoji
        drawLabel(c, label, box, k.labelSize, pressed ? INK : mAccent, true, true);
        return bmp;
    }

    private void drawLabel(Canvas c, String text, RectF box, float size, int color, boolean bold, boolean shadow)
    {
        if (text == null || text.isEmpty())
            return;
        Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
        paint.setTypeface(face(bold));
        paint.setTextSize(size);
        paint.setColor(color);
        paint.setTextAlign(Paint.Align.CENTER);
        if (shadow)
            paint.setShadowLayer(2 * mDp, 0, mDp, Color.argb(153, 0, 0, 0));
        Paint.FontMetrics fm = paint.getFontMetrics();
        c.drawText(text, box.centerX(), box.centerY() - (fm.ascent + fm.descent) / 2, paint);
    }

    private Bitmap paintDpad()
    {
        int bw = (int) Math.ceil(mDpadW + mMargin * 2), bh = (int) Math.ceil(mDpadH + mMargin * 2);
        Bitmap bmp = Bitmap.createBitmap(Math.max(1, bw), Math.max(1, bh), Bitmap.Config.ARGB_8888);
        Canvas c = new Canvas(bmp);
        float left = mMargin, top = mMargin, w = mDpadW, h = mDpadH;
        if (mDpadBg != null) {
            drawContained(c, mDpadBg, left, top, w, h);
            return bmp;
        }
        RectF box = new RectF(left, top, left + w, top + h);
        Path p = shape(left, top, w, h, Math.max(w, h));
        dropShadow(c, p, 0, 4, 16, Color.argb(128, 0, 0, 0));
        // radial-gradient(circle at 50% 38%, ...) reaches the farthest corner
        float gx = left + w * 0.5f, gy = top + h * 0.38f;
        float gr = (float) Math.hypot(w * 0.5f, h * 0.62f);
        Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
        fill.setShader(new RadialGradient(gx, gy, Math.max(1f, gr),
            Color.argb(solid(0.2f), 30, 41, 56), Color.argb(solid(0.4f), 13, 17, 23), Shader.TileMode.CLAMP));
        c.drawPath(p, fill);
        innerShadow(c, p, box, 2, 6, Color.argb(15, 255, 255, 255));
        Paint line = new Paint(Paint.ANTI_ALIAS_FLAG);
        line.setStyle(Paint.Style.STROKE);
        float bwid = 1.5f * mDp;
        line.setStrokeWidth(bwid);
        line.setColor(accent(0x88));
        c.drawPath(shape(left + bwid / 2, top + bwid / 2, w - bwid, h - bwid, Math.max(w, h)), line);
        // the four arrows, on a 100 x 100 grid
        float[][] arrows = {
            {50, 14, 42, 26, 58, 26}, {50, 86, 42, 74, 58, 74}, {14, 50, 26, 42, 26, 58}, {86, 50, 74, 42, 74, 58}};
        Paint ink = new Paint(Paint.ANTI_ALIAS_FLAG);
        ink.setColor(accent(0xCC));
        for (float[] a : arrows) {
            Path t = new Path();
            t.moveTo(left + a[0] / 100f * w, top + a[1] / 100f * h);
            t.lineTo(left + a[2] / 100f * w, top + a[3] / 100f * h);
            t.lineTo(left + a[4] / 100f * w, top + a[5] / 100f * h);
            t.close();
            c.drawPath(t, ink);
        }
        return bmp;
    }

    private Bitmap paintNub()
    {
        float w = mDpadInnerW * 0.42f, h = mDpadInnerH * 0.42f;
        int bw = (int) Math.ceil(w + mMargin * 2), bh = (int) Math.ceil(h + mMargin * 2);
        Bitmap bmp = Bitmap.createBitmap(Math.max(1, bw), Math.max(1, bh), Bitmap.Config.ARGB_8888);
        Canvas c = new Canvas(bmp);
        float left = mMargin, top = mMargin;
        if (mDpadNub != null) {
            drawContained(c, mDpadNub, left, top, w, h);
            return bmp;
        }
        Path p = shape(left, top, w, h, Math.max(w, h));
        dropShadow(c, p, 0, 0, 10, accent(0x66));
        dropShadow(c, p, 0, 3, 8, Color.argb(128, 0, 0, 0));
        float gx = left + w * 0.38f, gy = top + h * 0.32f;
        float gr = (float) Math.hypot(w * 0.62f, h * 0.68f);
        Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
        fill.setShader(new RadialGradient(gx, gy, Math.max(1f, gr), mAccent, accent(0xAA), Shader.TileMode.CLAMP));
        c.drawPath(p, fill);
        Paint line = new Paint(Paint.ANTI_ALIAS_FLAG);
        line.setStyle(Paint.Style.STROKE);
        line.setStrokeWidth(mDp);
        line.setColor(Color.argb(77, 0, 0, 0));
        c.drawPath(shape(left + mDp / 2, top + mDp / 2, w - mDp, h - mDp, Math.max(w, h)), line);
        return bmp;
    }

    /** Lays every control out for the current screen size and paints it. */
    private void rebuild()
    {
        int width = mView.getWidth(), height = mView.getHeight();
        mControls.clear();
        mDpadPicture = mNubPicture = null;
        if (!mEnabled || width <= 0 || height <= 0)
            return;
        mVmin = Math.min(width, height) / 100f;
        mMargin = 30 * mDp;

        if (mDpad != null) {
            mDpadCx = mDpad.cx / 100f * width;
            mDpadCy = mDpad.cy / 100f * height;
            // A drawn shape has a border and the border adds to the size, as in
            // the web overlay (the profile's size is the inside); a picture has none.
            float dpadBorder = mDpadBg != null ? 0 : 1.5f * mDp;
            mDpadInnerW = mDpad.w * mVmin;
            mDpadInnerH = mDpad.h * mVmin;
            mDpadW = mDpadInnerW + dpadBorder * 2;
            mDpadH = mDpadInnerH + dpadBorder * 2;
            mDpadPicture = paintDpad();
            mNubPicture = paintNub();
        }

        boolean hasGear = false, hasToggle = false;
        for (final Item it : mButtons) {
            boolean system = "gear".equals(it.role) || "toggle".equals(it.role);
            if (!it.show)
                continue;
            if (!system && !chosenVisible(String.valueOf(it.index)))
                continue;
            Control k = new Control();
            k.item = it;
            k.cx = it.cx / 100f * width;
            k.cy = it.cy / 100f * height;
            float border = it.img != null ? 0 : 1.5f * mDp;
            k.w = it.w * mVmin + border * 2;
            k.h = it.h * mVmin + border * 2;
            k.labelSize = Math.min(it.w, it.h) * 0.3f * mVmin;
            k.radius = it.square ? Math.min(it.w, it.h) * 0.14f * mVmin : Math.max(k.w, k.h);
            if ("gear".equals(it.role)) {
                k.kind = SYSTEM;
                k.always = true;
                k.action = this::togglePanel;
                hasGear = true;
            } else if ("toggle".equals(it.role)) {
                k.kind = SYSTEM;
                k.always = true;
                k.action = this::toggleHidden;
                hasToggle = true;
            } else if ("image".equals(it.role)) {
                k.kind = DECOR;
            } else {
                k.kind = BUTTON;
                k.code = keyOf(it);
            }
            mControls.add(k);
        }

        // extra keys: a column on the left, one button per key the player picked
        int[] inset = safeInsets();
        int shown = 0;
        for (int i = 0; i < mExtraCount; i++) {
            int code = mExtraKeys.optInt(i, 0);
            if (code == 0)
                continue;
            Control k = new Control();
            k.kind = EXTRA;
            k.code = code;
            k.cx = Math.max(0.04f * width, inset[0]);
            k.cy = (20 + shown * 14) / 100f * height;
            k.w = k.h = 11 * mVmin + 3 * mDp;
            k.labelSize = 11 * 0.3f * mVmin;
            k.radius = k.w;
            mControls.add(k);
            shown++;
        }

        // a profile without its own system buttons gets them in the top corners
        if (!hasGear || !hasToggle) {
            float size = 8.5f * mVmin + 2 * mDp;
            float top = Math.max(8 * mDp, inset[1]);
            if (!hasGear) {
                Control k = new Control();
                k.kind = SYSTEM;
                k.always = true;
                k.code = 0;
                k.action = this::togglePanel;
                k.w = k.h = size;
                k.radius = 12 * mDp;
                k.cx = Math.max(8 * mDp, inset[0]) + size / 2;
                k.cy = top + size / 2;
                mControls.add(k);
            }
            if (!hasToggle) {
                Control k = new Control();
                k.kind = SYSTEM;
                k.always = true;
                k.code = 1;
                k.action = this::toggleHidden;
                k.w = k.h = size;
                k.radius = 12 * mDp;
                k.cx = width - Math.max(8 * mDp, inset[2]) - size / 2;
                k.cy = top + size / 2;
                mControls.add(k);
            }
        }

        for (Control k : mControls) {
            k.rest = paintButton(k, false);
            if (k.kind == BUTTON || k.kind == EXTRA)
                k.pressed = paintButton(k, true);
        }
        mView.invalidate();
    }

    /** Left, top and right of the part of the screen a cutout takes. */
    private int[] safeInsets()
    {
        int[] r = {0, 0, 0};
        if (Build.VERSION.SDK_INT >= 28) {
            WindowInsets insets = getRootWindowInsets();
            DisplayCutout cut = insets != null ? insets.getDisplayCutout() : null;
            if (cut != null) {
                r[0] = cut.getSafeInsetLeft();
                r[1] = cut.getSafeInsetTop();
                r[2] = cut.getSafeInsetRight();
            }
        }
        return r;
    }

    private boolean dpadShown()
    {
        return mDpad != null && mDpadPicture != null && chosenVisible("dpad");
    }

    /* ------------------------------------------------------------------
     * The surface that shows the controls and takes the fingers
     * ---------------------------------------------------------------- */

    private class PadView extends View
    {
        /* who each finger belongs to: a Control, DPAD, or GAME */
        private final SparseArray<Object> mOwner = new SparseArray<>();
        private final Object DPAD = new Object(), GAME = new Object();
        private final Paint mPaint = new Paint(Paint.FILTER_BITMAP_FLAG);

        PadView(Context context)
        {
            super(context);
        }

        @Override
        protected void onSizeChanged(int w, int h, int oldw, int oldh)
        {
            super.onSizeChanged(w, h, oldw, oldh);
            rebuild();
        }

        @Override
        protected void onDraw(Canvas canvas)
        {
            mPaint.setAlpha(Math.round(255 * mOpacity));
            if (!mHidden) {
                if (dpadShown()) {
                    canvas.drawBitmap(mDpadPicture, mDpadCx - mDpadW / 2 - mMargin, mDpadCy - mDpadH / 2 - mMargin, mPaint);
                    float nx = mDpadCx + Math.max(-1f, Math.min(1f, mNubDx)) * 0.28f * mDpadInnerW;
                    float ny = mDpadCy + Math.max(-1f, Math.min(1f, mNubDy)) * 0.28f * mDpadInnerH;
                    canvas.drawBitmap(mNubPicture, nx - mDpadInnerW * 0.21f - mMargin, ny - mDpadInnerH * 0.21f - mMargin, mPaint);
                }
                for (Control k : mControls)
                    if (!k.always)
                        drawControl(canvas, k);
            }
            for (Control k : mControls)
                if (k.always)
                    drawControl(canvas, k);
        }

        private void drawControl(Canvas canvas, Control k)
        {
            Bitmap bmp = k.down && k.pressed != null ? k.pressed : k.rest;
            if (bmp == null)
                return;
            float left = k.cx - k.w / 2 - mMargin, top = k.cy - k.h / 2 - mMargin;
            if (k.down && (k.kind == BUTTON || k.kind == EXTRA)) {
                canvas.save();
                canvas.scale(0.92f, 0.92f, k.cx, k.cy);
                canvas.drawBitmap(bmp, left, top, mPaint);
                canvas.restore();
            } else {
                canvas.drawBitmap(bmp, left, top, mPaint);
            }
        }

        private boolean inside(float x, float y, float cx, float cy, float w, float h, float radius)
        {
            float dx = x - cx, dy = y - cy;
            if (Math.abs(dx) > w / 2 || Math.abs(dy) > h / 2)
                return false;
            if (radius * 2 >= Math.min(w, h) - 0.01f) {
                float nx = dx / (w / 2), ny = dy / (h / 2);
                return nx * nx + ny * ny <= 1f;
            }
            // rounded box: only the corners can miss
            float ex = Math.abs(dx) - (w / 2 - radius), ey = Math.abs(dy) - (h / 2 - radius);
            return ex <= 0 || ey <= 0 || ex * ex + ey * ey <= radius * radius;
        }

        /** The control under a point, topmost first; DPAD; or GAME. */
        private Object find(float x, float y)
        {
            for (int pass = 0; pass < 2; pass++) {
                boolean always = pass == 0;      // system buttons are drawn last, so they are on top
                if (!always && mHidden)
                    break;
                for (int i = mControls.size() - 1; i >= 0; i--) {
                    Control k = mControls.get(i);
                    if (k.always != always || k.kind == DECOR)
                        continue;
                    if (inside(x, y, k.cx, k.cy, k.w, k.h, k.radius))
                        return k;
                }
            }
            if (!mHidden && dpadShown() && inside(x, y, mDpadCx, mDpadCy, mDpadW, mDpadH, Math.max(mDpadW, mDpadH)))
                return DPAD;
            return GAME;
        }

        private void pull(float x, float y)
        {
            float dx = (x - mDpadCx) / (mDpadW / 2), dy = (y - mDpadCy) / (mDpadH / 2);
            final float threshold = 0.32f;
            boolean[] want = {dx < -threshold, dy < -threshold, dx > threshold, dy > threshold};
            for (int i = 0; i < 4; i++) {
                if (want[i] != mDirection[i]) {
                    mDirection[i] = want[i];
                    sendKey(DIRECTION_CODES[i], want[i]);
                }
            }
            mNubDx = dx;
            mNubDy = dy;
            invalidate();
        }

        private void letGo()
        {
            for (int i = 0; i < 4; i++) {
                if (mDirection[i]) {
                    mDirection[i] = false;
                    sendKey(DIRECTION_CODES[i], false);
                }
            }
            mNubDx = mNubDy = 0;
            invalidate();
        }

        private void toGame(MotionEvent event, int index, int action)
        {
            int device = event.getDeviceId();
            if (device < 0)
                device -= 1;                       // -1 is taken by the engine for made-up events
            float pressure = Math.min(1f, event.getPressure(index));
            SDLActivity.onNativeTouch(device, event.getPointerId(index), action,
                event.getX(index) / Math.max(1, getWidth()), event.getY(index) / Math.max(1, getHeight()), pressure);
        }

        private void begin(MotionEvent event, int index)
        {
            Object owner = find(event.getX(index), event.getY(index));
            mOwner.put(event.getPointerId(index), owner);
            if (owner == GAME) {
                toGame(event, index, MotionEvent.ACTION_DOWN);
            } else if (owner == DPAD) {
                pull(event.getX(index), event.getY(index));
            } else {
                Control k = (Control) owner;
                k.down = true;
                if (k.kind == BUTTON || k.kind == EXTRA)
                    sendKey(k.code, true);
                invalidate();
            }
        }

        private void end(MotionEvent event, int index, boolean cancelled)
        {
            int id = event.getPointerId(index);
            Object owner = mOwner.get(id);
            mOwner.remove(id);
            if (owner == null)
                return;
            if (owner == GAME) {
                toGame(event, index, MotionEvent.ACTION_UP);
            } else if (owner == DPAD) {
                letGo();
            } else {
                Control k = (Control) owner;
                k.down = false;
                if (k.kind == BUTTON || k.kind == EXTRA) {
                    sendKey(k.code, false);
                } else if (k.kind == SYSTEM && !cancelled && k.action != null) {
                    long now = android.os.SystemClock.uptimeMillis();
                    if (now - k.lastTap > 300) {    // one touch, one action
                        k.lastTap = now;
                        k.action.run();
                    }
                }
                invalidate();
            }
        }

        @Override
        public boolean onTouchEvent(MotionEvent event)
        {
            // a mouse is not a finger: the engine reads it by itself
            int source = event.getSource();
            if (source == InputDevice.SOURCE_MOUSE || source == (InputDevice.SOURCE_MOUSE | InputDevice.SOURCE_TOUCHSCREEN))
                return false;
            if (!mEnabled)
                return false;

            switch (event.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    begin(event, 0);
                    break;
                case MotionEvent.ACTION_POINTER_DOWN:
                    begin(event, event.getActionIndex());
                    break;
                case MotionEvent.ACTION_MOVE:
                    for (int i = 0; i < event.getPointerCount(); i++) {
                        Object owner = mOwner.get(event.getPointerId(i));
                        if (owner == GAME)
                            toGame(event, i, MotionEvent.ACTION_MOVE);
                        else if (owner == DPAD)
                            pull(event.getX(i), event.getY(i));
                    }
                    break;
                case MotionEvent.ACTION_UP:
                    end(event, 0, false);
                    break;
                case MotionEvent.ACTION_POINTER_UP:
                    end(event, event.getActionIndex(), false);
                    break;
                case MotionEvent.ACTION_CANCEL:
                    for (int i = 0; i < event.getPointerCount(); i++)
                        end(event, i, true);
                    break;
                default:
                    break;
            }
            return true;
        }
    }

    /* ------------------------------------------------------------------
     * What the system buttons do
     * ---------------------------------------------------------------- */

    private void toggleHidden()
    {
        mHidden = !mHidden;
        if (mHidden)
            mView.letGo();
        mView.invalidate();
    }

    private void togglePanel()
    {
        if (mPanel != null) {
            removeView(mPanel);
            mPanel = null;
            return;
        }
        mPanel = buildPanel();
        addView(mPanel);
    }

    /* ------------------------------------------------------------------
     * The settings panel
     * ---------------------------------------------------------------- */

    private TextView text(String s, float vmin, int color, boolean bold)
    {
        TextView t = new TextView(mActivity);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_PX, vmin * mVmin);
        t.setTextColor(color);
        t.setIncludeFontPadding(false);
        t.setTypeface(face(bold));
        return t;
    }

    private View section(String s)
    {
        TextView t = text(s, 2.5f, mAccent, true);
        t.setAlpha(0.9f);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(0, Math.round(6 * mDp), 0, Math.round(8 * mDp));
        t.setLayoutParams(lp);
        return t;
    }

    private LinearLayout row(int gapDp, int bottomDp)
    {
        LinearLayout row = new LinearLayout(mActivity);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(0, 0, 0, Math.round(bottomDp * mDp));
        row.setLayoutParams(lp);
        row.setTag(gapDp);
        return row;
    }

    private void put(LinearLayout row, View v, int width, float weight)
    {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(width, ViewGroup.LayoutParams.WRAP_CONTENT, weight);
        if (row.getChildCount() > 0)
            lp.leftMargin = Math.round((Integer) row.getTag() * mDp);
        row.addView(v, lp);
    }

    /** A tick box in the control's colour. */
    private class Tick extends View
    {
        boolean checked;
        Runnable onChange;

        Tick(Context context, boolean checked)
        {
            super(context);
            this.checked = checked;
            setOnClickListener(v -> {
                Tick.this.checked = !Tick.this.checked;
                invalidate();
                if (onChange != null)
                    onChange.run();
            });
        }

        @Override
        protected void onMeasure(int widthSpec, int heightSpec)
        {
            int side = Math.round(5 * mVmin);
            setMeasuredDimension(side, side);
        }

        @Override
        protected void onDraw(Canvas c)
        {
            float s = getWidth(), r = s * 0.12f;
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
            RectF box = new RectF(mDp, mDp, s - mDp, s - mDp);
            if (checked) {
                p.setColor(mAccent);
                c.drawRoundRect(box, r, r, p);
                p.setColor(INK);
                p.setStyle(Paint.Style.STROKE);
                p.setStrokeWidth(s * 0.13f);
                p.setStrokeCap(Paint.Cap.SQUARE);
                Path check = new Path();
                check.moveTo(s * 0.24f, s * 0.52f);
                check.lineTo(s * 0.43f, s * 0.70f);
                check.lineTo(s * 0.78f, s * 0.28f);
                c.drawPath(check, p);
            } else {
                p.setColor(Color.WHITE);
                c.drawRoundRect(box, r, r, p);
                p.setStyle(Paint.Style.STROKE);
                p.setStrokeWidth(mDp);
                p.setColor(0xFF767676);
                c.drawRoundRect(box, r, r, p);
            }
        }
    }

    interface KeyPicked
    {
        void picked(int code);
    }

    /** A drop-down that lists the keys. */
    private View keyChooser(int current, final KeyPicked onPick)
    {
        final TextView t = new TextView(mActivity) {
            @Override
            protected void onDraw(Canvas c)
            {
                super.onDraw(c);
                // the little arrow at the right end
                Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
                paint.setStyle(Paint.Style.STROKE);
                paint.setStrokeWidth(1.6f * mDp);
                paint.setStrokeCap(Paint.Cap.ROUND);
                paint.setStrokeJoin(Paint.Join.ROUND);
                paint.setColor(Color.WHITE);
                float x = getWidth() - 14 * mDp, y = getHeight() / 2f, a = 4.5f * mDp;
                Path arrow = new Path();
                arrow.moveTo(x - a, y - a / 2);
                arrow.lineTo(x, y + a / 2);
                arrow.lineTo(x + a, y - a / 2);
                c.drawPath(arrow, paint);
            }
        };
        t.setText(KEY_NAMES[keyPosition(current)]);
        t.setTextSize(TypedValue.COMPLEX_UNIT_PX, 2.6f * mVmin);
        t.setTextColor(Color.WHITE);
        t.setIncludeFontPadding(false);
        t.setTypeface(face(false));
        final int[] chosen = {keyPosition(current)};
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.argb(230, 13, 17, 23));
        bg.setCornerRadius(8 * mDp);
        bg.setStroke(Math.max(1, Math.round(mDp)), accent(0x66));
        t.setBackground(bg);
        t.setPadding(Math.round(12 * mDp), Math.round(8 * mDp), Math.round(28 * mDp), Math.round(8 * mDp));
        t.setSingleLine(true);
        t.setOnClickListener(v -> new AlertDialog.Builder(mActivity)
            .setSingleChoiceItems(KEY_NAMES, chosen[0], (dialog, which) -> {
                chosen[0] = which;
                t.setText(KEY_NAMES[which]);
                onPick.picked(KEY_CODES[which]);
                dialog.dismiss();
            })
            .show());
        return t;
    }

    private View buildPanel()
    {
        final int width = getWidth(), height = getHeight();
        final int white82 = Color.argb(209, 255, 255, 255);

        LinearLayout body = new LinearLayout(mActivity);
        body.setOrientation(LinearLayout.VERTICAL);
        body.setPadding(Math.round(20 * mDp), Math.round(18 * mDp), Math.round(20 * mDp), Math.round(18 * mDp));

        TextView title = text("Controles na tela", 3.4f, mAccent, true);
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tlp.bottomMargin = Math.round(4 * mDp);
        body.addView(title, tlp);
        TextView sub = text("Troque a tecla de cada botão. Fica salvo neste jogo.", 2.3f, Color.argb(166, 255, 255, 255), false);
        LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        slp.bottomMargin = Math.round(14 * mDp);
        body.addView(sub, slp);

        // opacity
        body.addView(section("Opacidade dos controles"));
        LinearLayout opacityRow = row(10, 12);
        final SeekBar slider = new SeekBar(mActivity);
        slider.setMax(16);                                  // 20% to 100% in steps of 5
        slider.setProgress(Math.round((mOpacity * 100 - 20) / 5f));
        {
            float track = 6 * mDp;
            GradientDrawable empty = new GradientDrawable();
            empty.setColor(0xFFEFEFEF);
            empty.setCornerRadius(track);
            GradientDrawable full = new GradientDrawable();
            full.setColor(mAccent);
            full.setCornerRadius(track);
            android.graphics.drawable.ClipDrawable filled =
                new android.graphics.drawable.ClipDrawable(full, Gravity.START, android.graphics.drawable.ClipDrawable.HORIZONTAL);
            android.graphics.drawable.LayerDrawable bar =
                new android.graphics.drawable.LayerDrawable(new android.graphics.drawable.Drawable[] {empty, filled});
            bar.setId(0, android.R.id.background);
            bar.setId(1, android.R.id.progress);
            int inset = Math.round(5 * mDp);
            bar.setLayerInset(0, 0, inset, 0, inset);
            bar.setLayerInset(1, 0, inset, 0, inset);
            slider.setProgressDrawable(bar);
            GradientDrawable thumb = new GradientDrawable();
            thumb.setShape(GradientDrawable.OVAL);
            thumb.setColor(mAccent);
            int size = Math.round(16 * mDp);
            thumb.setSize(size, size);
            slider.setThumb(thumb);
            slider.setThumbOffset(0);
            slider.setSplitTrack(false);
            slider.setMinimumHeight(size);
            slider.setPadding(0, 0, 0, 0);
            if (Build.VERSION.SDK_INT >= 29) {
                slider.setMinHeight(size);
                slider.setMaxHeight(size);
            }
        }
        final TextView percent = text(Math.round(mOpacity * 100) + "%", 2.6f, Color.WHITE, false);
        percent.setGravity(Gravity.END);
        slider.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar bar, int progress, boolean fromUser)
            {
                int value = 20 + progress * 5;
                mOpacity = value / 100f;
                percent.setText(value + "%");
                saveChoices();
                mView.invalidate();
            }

            @Override
            public void onStartTrackingTouch(SeekBar bar)
            {
            }

            @Override
            public void onStopTrackingTouch(SeekBar bar)
            {
            }
        });
        put(opacityRow, slider, 0, 1f);
        put(opacityRow, percent, Math.round(13 * mVmin), 0f);
        body.addView(opacityRow);

        // d-pad on/off
        if (mDpad != null) {
            body.addView(section("Direcional"));
            LinearLayout r = row(8, 12);
            final Tick tick = new Tick(mActivity, chosenVisible("dpad"));
            tick.onChange = () -> {
                try {
                    mVisible.put("dpad", tick.checked);
                } catch (JSONException ignored) {
                }
                saveChoices();
                if (!tick.checked)
                    mView.letGo();
                mView.invalidate();
            };
            put(r, tick, ViewGroup.LayoutParams.WRAP_CONTENT, 0f);
            put(r, text("Mostrar o D-Pad (direcional)", 2.6f, white82, false), 0, 1f);
            body.addView(r);
        }

        // the profile's buttons: show or hide, and which key
        boolean any = false;
        for (Item it : mButtons)
            if (!"gear".equals(it.role) && !"toggle".equals(it.role))
                any = true;
        if (any) {
            body.addView(section("Botões (marque p/ mostrar na tela; troque a tecla)"));
            for (final Item it : mButtons) {
                if ("gear".equals(it.role) || "toggle".equals(it.role))
                    continue;
                final String key = String.valueOf(it.index);
                LinearLayout r = row(8, 10);
                final Tick tick = new Tick(mActivity, chosenVisible(key));
                tick.onChange = () -> {
                    try {
                        mVisible.put(key, tick.checked);
                    } catch (JSONException ignored) {
                    }
                    saveChoices();
                    rebuild();
                };
                put(r, tick, ViewGroup.LayoutParams.WRAP_CONTENT, 0f);
                boolean decor = "image".equals(it.role);
                String name = !it.label.isEmpty() ? it.label : (decor ? "Imagem " : "Botão ") + (it.index + 1);
                put(r, text(name, 2.6f, white82, false), 0, 1f);
                if (!decor) {
                    put(r, keyChooser(keyOf(it), code -> {
                        try {
                            mKeyOf.put(key, code);
                        } catch (JSONException ignored) {
                        }
                        saveChoices();
                        rebuild();
                    }), Math.round(30 * mVmin), 0f);
                }
                body.addView(r);
            }
        }

        // extra keys
        body.addView(section("Teclas extras"));
        for (int i = 0; i < mExtraCount; i++) {
            final int slot = i;
            LinearLayout r = row(10, 10);
            put(r, text("Extra " + (i + 1), 2.6f, white82, false), Math.round(24 * mVmin), 0f);
            put(r, keyChooser(mExtraKeys.optInt(i, 0), code -> {
                try {
                    while (mExtraKeys.length() <= slot)
                        mExtraKeys.put(0);
                    mExtraKeys.put(slot, code);
                } catch (JSONException ignored) {
                }
                saveChoices();
                rebuild();
            }), 0, 1f);
            body.addView(r);
        }

        TextView close = text("Fechar", 2.7f, INK, true);
        close.setGravity(Gravity.CENTER);
        GradientDrawable closeBg = new GradientDrawable();
        closeBg.setColor(mAccent);
        closeBg.setCornerRadius(8 * mDp);
        close.setBackground(closeBg);
        close.setPadding(Math.round(9 * mDp), Math.round(9 * mDp), Math.round(9 * mDp), Math.round(9 * mDp));
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        clp.topMargin = Math.round(12 * mDp);
        close.setOnClickListener(v -> {
            if (mPanel != null) {
                removeView(mPanel);
                mPanel = null;
            }
        });
        body.addView(close, clp);

        // no taller than 82% of the screen: beyond that it scrolls
        ScrollView scroll = new ScrollView(mActivity) {
            @Override
            protected void onMeasure(int widthSpec, int heightSpec)
            {
                // 82% of the screen is the inside; the padding and the border add to it
                super.onMeasure(widthSpec, MeasureSpec.makeMeasureSpec(Math.round(height * 0.82f + 38 * mDp), MeasureSpec.AT_MOST));
            }
        };
        scroll.setVerticalScrollBarEnabled(false);
        scroll.setOverScrollMode(View.OVER_SCROLL_NEVER);
        scroll.addView(body, new ScrollView.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(PANEL_COLOR);
        bg.setCornerRadius(14 * mDp);
        bg.setStroke(Math.max(1, Math.round(mDp)), accent(0x66));
        scroll.setBackground(bg);
        scroll.setClipToOutline(true);
        if (Build.VERSION.SDK_INT >= 21)
            scroll.setElevation(12 * mDp);
        // a touch inside the panel is the panel's: it must not fall through to the game
        scroll.setClickable(true);

        int panelWidth = Math.min(Math.round(width * 0.92f), Math.round(66 * mVmin + 42 * mDp));
        LayoutParams lp = new LayoutParams(panelWidth, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER);
        scroll.setLayoutParams(lp);
        return scroll;
    }
}
