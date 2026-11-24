package xyz.whcself.hermit.shell;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.text.InputType;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Space;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONObject;
import org.json.JSONTokener;

import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;
import java.util.Locale;

/**
 * Draws a {@code screen} tree with the platform's own views.
 *
 * <p>This is the whole point of a forged app: the agent writes data, not
 * code. A node is an object with a {@code type} and, depending on the type,
 * a handful of documented keys:
 *
 * <pre>
 *   {"type":"column","gap":12,"pad":16,"children":[...]}
 *   {"type":"row",...}                 lay children out across
 *   {"type":"scroll","children":[...]} scrolls its single child
 *   {"type":"text","text":"hi","size":16,"bold":true,"color":"#888"}
 *   {"type":"button","text":"Go","action":"doThing"}
 *   {"type":"field","bind":"name","hint":"Your name"}
 *   {"type":"check","bind":"done","text":"Done"}
 *   {"type":"list","bind":"items","item":"{title}"}     repeats a child
 *   {"type":"spacer","size":8}
 * </pre>
 *
 * <p>Every node also takes {@code color}, {@code bg}, {@code pad}, {@code
 * gap}, {@code size} and {@code weight}. A {@code bind} names a key in the
 * app's state: a field writes what the user types, a text reads what is
 * there, and {@code {key}} inside any string is substituted before it is
 * shown, so a label can follow state without a line of logic.
 *
 * <p>Actions are declarative too. A button's {@code action} is an object or
 * a string naming one of the built-ins:
 *
 * <pre>
 *   {"do":"set","key":"name","value":"..."}   write a state key
 *   {"do":"append","key":"items","value":...} append to a state array
 *   {"do":"toggle","key":"done"}              flip a boolean
 *   {"do":"clear","key":"items"}              reset to [] or ""
 *   {"do":"toast","text":"saved"}
 *   {"do":"lua","key":"out","code":"return 1+1"}
 *   {"do":"uninstall"}                        the system's remove dialog
 * </pre>
 *
 * <p>{@code lua} is the escape hatch onto real code: the state is readable
 * as the {@code state} table and the return value is written back (a table
 * key by key, a scalar into {@code key}/{@code into}). {@code uninstall}
 * opens the platform's own "remove this app" dialog — a forged app has no
 * other way to delete itself, and none is silently possible.
 *
 * <p>Unknown types render nothing rather than crash: a spec is data from
 * outside this APK, and a bad node must not take the app down.
 */
final class ForgeRenderer {

    private final Activity ctx;
    private final JSONObject spec;
    private final JSONObject state;
    private final Runnable onChange;
    private final ForgeDevice device;

    ForgeRenderer(Activity ctx, JSONObject spec, JSONObject state, Runnable onChange) {
        this.ctx = ctx;
        this.spec = spec;
        this.state = state == null ? new JSONObject() : state;
        this.onChange = onChange;
        this.device = new ForgeDevice(ctx);
        this.device.bind(this.state);
        /* The ticking key has to be known before the first tree is built:
         * the text views register themselves as they are created, and a
         * second walk to find them again would be the same work twice. */
        readTick();
    }

    /** Re-render the whole tree: after a state change, that is cheaper to get
     *  right than diffing, and a screen is small. */
    private ViewGroup host;
    private JSONObject screen;

    /* ── live text ───────────────────────────────────────────────────
     *
     * A stopwatch cannot be a state change per frame: re-rendering the tree
     * ten times a second would rebuild every view, drop focus out of any
     * field and flicker. So the text views whose contents follow a state key
     * are registered as they are built, and a change to that key re-runs
     * their substitution — the tree stays as it is. That covers the clock
     * (`tick` below) and every device value (sensors, battery, HTTP), which
     * arrive asynchronously and would otherwise rebuild the screen while the
     * user is typing into it. */

    private final Handler clock = new Handler(Looper.getMainLooper());
    private JSONObject tickSpec;
    /** State key -> the text views showing it. A template may mention more
     *  than one key; it is registered under each. */
    private final java.util.Map<String, List<TextView>> liveViews =
            new java.util.HashMap<>();
    /** The template a registered view was built from, so a repaint can re-run
     *  the same substitution instead of keeping a stale string. */
    private final java.util.Map<TextView, String> liveTemplates =
            new java.util.HashMap<>();
    private String tickKey;
    private boolean ticking;
    /** The instant the last tick accounted for, 0 when there is none: a
     *  stopped clock has no previous instant, and the next start must not
     *  count the time it was stopped as elapsed. */
    private long lastStamp;
    /** When the Activity went to the background while the clock was running,
     *  0 otherwise. The time away is added back on resume. */
    private long pausedAt;

    /** The spec's `tick` block, if it has one. */
    private void readTick() {
        JSONObject t = spec.optJSONObject("tick");
        tickSpec = t;
        tickKey = t == null ? "" : t.optString("into", "");
        if (tickSpec == null || tickKey.isEmpty()) ticking = false;
    }

    private int tickEvery() {
        if (tickSpec == null) return 0;
        int ms = tickSpec.optInt("every", 100);
        return ms < 16 ? 16 : ms; // a spec cannot ask for a busy loop
    }

    /** Start the clock. Called from the Activity's onResume. */
    void resumeClock() {
        if (tickSpec == null || tickKey.isEmpty() || ticking) return;
        ticking = true;
        long now = SystemClock.elapsedRealtime();
        long away = pausedAt == 0 ? 0 : now - pausedAt;
        pausedAt = 0;
        if (away > 0) {
            // A stopwatch that ran while the app was in the background kept
            // running: the time away from the screen is as real as the time
            // on it, so it is added in one step — otherwise the next tick's
            // delta would grow into a jump.
            applyElapsed(away);
        }
        lastStamp = now;
        clock.postDelayed(pump, tickEvery());
    }

    /** Stop it in onPause: a background view tree has nothing to repaint. */
    void pauseClock() {
        if (ticking && isRunning()) pausedAt = SystemClock.elapsedRealtime();
        ticking = false;
        lastStamp = 0;
        clock.removeCallbacks(pump);
    }

    /** Release the sensors: a listener left registered keeps the device's
     *  sensor hub awake behind the lock screen. */
    void pauseDevice() {
        device.stopSensors();
    }

    private final Runnable pump = new Runnable() {
        @Override public void run() {
            if (!ticking) return;
            advance();
            clock.postDelayed(this, tickEvery());
        }
    };

    /** The `if` key, as a truth value: no `if` means "always run". */
    private boolean isRunning() {
        String cond = tickSpec == null ? "" : tickSpec.optString("if", "");
        return cond.isEmpty() || state.optBoolean(cond, false);
    }

    /** One tick: add the time that has really passed to `into` and repaint
     *  only the views that show it.
     *
     * <p>The step is measured with elapsedRealtime() rather than taken to be
     * `every`: a Handler is late under load, and a stopwatch that adds 100ms
     * ten times a second quietly loses whatever the main thread spent
     * drawing. Measuring is what keeps the readout honest after a minute.
     *
     * <p>Everything the DSL has to say about time lives in this block, which
     * is why `total` (count down from it) and `done` (raise this key at zero)
     * are here: without them a countdown would need arithmetic in a spec. */
    private void advance() {
        if (tickSpec == null || tickKey.isEmpty()) return;
        if (!isRunning()) {
            // A stopped clock has no previous instant: starting again must
            // not count the time it was stopped as elapsed.
            lastStamp = 0;
            return;
        }
        long now = SystemClock.elapsedRealtime();
        long delta = lastStamp == 0 ? 0 : now - lastStamp;
        lastStamp = now;
        // A stalled main thread (a GC pause, a long layout) must not make
        // the readout jump a second at once: one dropped tick is capped.
        if (delta > 1000) delta = 1000;
        applyElapsed(delta);
    }

    /** Add `delta` milliseconds of real time to the ticking key, and flip the
     *  app into its finished state if that is a countdown reaching zero.
     *  Returns true when the tree has to be rebuilt. */
    private boolean applyElapsed(long delta) {
        if (delta < 0) delta = 0;
        long total = tickSpec.optLong("total", 0);
        // A countdown stores what is left, so its elapsed time is the other
        // side of `total`; a stopwatch stores the elapsed time itself.
        long elapsed = (total > 0 ? total - state.optLong(tickKey, 0)
                                  : state.optLong(tickKey, 0)) + delta;
        long value = elapsed;
        boolean finished = false;
        if (total > 0 && elapsed >= total) {
            value = 0;
            finished = true;
        } else if (total > 0) {
            value = total - elapsed;
        }
        try {
            state.put(tickKey, value);
            if (finished) {
                String done = tickSpec.optString("done", "");
                if (!done.isEmpty()) state.put(done, true);
                String cond = tickSpec.optString("if", "");
                if (!cond.isEmpty()) state.put(cond, false);
            }
        } catch (Exception e) {
            return false;
        }
        if (!finished) {
            repaint(tickKey);
            return false;
        }
        // The tree itself changes (a "done" label appears, the buttons swap
        // roles), so this tick does pay for a full rebuild — once, at the
        // end, instead of on every frame.
        if (onChange != null) onChange.run();
        if (host != null) renderInto(host);
        return true;
    }

    /** Re-run the substitution for the views that show `key`, and for
     *  nothing else: the tree keeps its focus and does not flicker. */
    private void repaint(String key) {
        List<TextView> views = liveViews.get(key);
        if (views == null) return;
        // A view can be listed under several keys; the copy keeps a repaint
        // from seeing a list that changed while it walked it.
        for (TextView tv : new ArrayList<>(views)) {
            String t = liveTemplates.get(tv);
            if (t != null) tv.setText(interpolate(t));
        }
    }

    void renderInto(ViewGroup container) {
        this.host = container;
        JSONObject s = spec.optJSONObject("screen");
        this.screen = s == null ? new JSONObject() : s;
        container.removeAllViews();
        // build() registers the live views again as it creates them, so the
        // previous tree's views are dropped here: otherwise every rebuild
        // would leave them in the maps, repainted forever and never shown.
        liveViews.clear();
        liveTemplates.clear();
        View v = build(screen);
        if (v != null) {
            container.addView(v, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT));
        }
    }

    @SuppressWarnings("unused")
    private ViewGroup getHost() {
        return host;
    }

    // ── building ──────────────────────────────────────────────────────

    private View build(JSONObject node) {
        if (node == null) return null;
        String type = node.optString("type", "text");
        switch (type) {
            case "column": return container(node, LinearLayout.VERTICAL);
            case "row": return container(node, LinearLayout.HORIZONTAL);
            case "scroll": return scroll(node);
            case "text": return text(node);
            case "button": return button(node);
            case "field": return field(node);
            case "check": return check(node);
            case "list": return list(node);
            case "spacer": return spacer(node);
            case "divider": return divider();
            default: return null;
        }
    }

    private LinearLayout container(JSONObject node, int orientation) {
        LinearLayout box = new LinearLayout(ctx);
        box.setOrientation(orientation);
        box.setGravity(orientation == LinearLayout.VERTICAL ? Gravity.TOP : Gravity.CENTER_VERTICAL);
        applyBox(box, node);
        addChildren(box, node);
        return box;
    }

    private View scroll(JSONObject node) {
        ScrollView sv = new ScrollView(ctx);
        sv.setFillViewport(true);
        LinearLayout inner = new LinearLayout(ctx);
        inner.setOrientation(LinearLayout.VERTICAL);
        applyBox(inner, node);
        addChildren(inner, node);
        sv.addView(inner, new ScrollView.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return sv;
    }

    private void addChildren(LinearLayout box, JSONObject node) {
        JSONArray kids = node.optJSONArray("children");
        if (kids == null) return;
        boolean vertical = box.getOrientation() == LinearLayout.VERTICAL;
        for (int i = 0; i < kids.length(); i++) {
            JSONObject cn = kids.optJSONObject(i);
            View child = build(cn);
            if (child == null) continue;
            // A column stacks full-width children: that is what makes a
            // readout right-align across the screen and a row of keys span
            // it. A row wraps its children instead, so equal weights divide
            // the width between them.
            //
            // A child that already sized itself (a spacer's height, a
            // divider's 1px rule) keeps that size: overriding it would
            // collapse the rule to nothing and hand its space to whatever
            // carries a weight.
            int fixed = child.getLayoutParams() instanceof LinearLayout.LayoutParams
                    ? ((LinearLayout.LayoutParams) child.getLayoutParams()).height
                    : ViewGroup.LayoutParams.WRAP_CONTENT;
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    vertical ? ViewGroup.LayoutParams.MATCH_PARENT
                             : ViewGroup.LayoutParams.WRAP_CONTENT,
                    fixed);
            double weight = cn == null ? 0 : cn.optDouble("weight", 0);
            if (weight > 0) {
                // Weight applies to the axis the box lays out on: a column
                // divides height, a row divides width. Setting width to 0 in
                // a column (which is what this did) collapsed every weighted
                // child to nothing.
                if (vertical) lp.height = 0;
                else lp.width = 0;
                lp.weight = (float) weight;
            }
            if (cn != null && cn.optBoolean("fill", false) && !vertical) {
                lp.width = ViewGroup.LayoutParams.MATCH_PARENT;
            }
            box.addView(child, lp);
        }
    }

    private TextView text(JSONObject node) {
        TextView tv = new TextView(ctx);
        String template = node.optString("text", "");
        tv.setText(interpolate(template));
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, (float) node.optDouble("size", 16));
        if (node.optBoolean("bold", false)) tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setTextColor(parseColor(node.optString("color", "#e8e8e8"), 0xffe8e8e8));
        if (node.has("mono") && node.optBoolean("mono", false))
            tv.setTypeface(Typeface.MONOSPACE);
        int letter = (int) node.optDouble("letterSpacing", 0);
        if (letter != 0) tv.setLetterSpacing((float) node.optDouble("letterSpacing", 0));
        applyBox(tv, node);
        bindText(tv, node);
        watchLive(tv, template);
        return tv;
    }

    private Button button(JSONObject node) {
        Button b = new Button(ctx);
        b.setText(interpolate(node.optString("text", "")));
        b.setAllCaps(false);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, (float) node.optDouble("size", 15));
        final JSONObject action = node.optJSONObject("action");
        if (action != null) {
            b.setOnClickListener(v -> runAction(action));
        }
        applyBox(b, node);
        bindText(b, node);
        return b;
    }

    private EditText field(JSONObject node) {
        EditText e = new EditText(ctx);
        final String bind = node.optString("bind", "");
        e.setHint(interpolate(node.optString("hint", "")));
        if (!bind.isEmpty()) {
            String cur = state.optString(bind, "");
            if (!cur.equals(e.getText().toString())) e.setText(cur);
        }
        String input = node.optString("input", "text");
        if ("number".equals(input)) {
            e.setInputType(InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL);
        } else if ("multiline".equals(input)) {
            e.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE);
            e.setMinLines(3);
            e.setGravity(Gravity.TOP | Gravity.START);
        }
        e.setTextColor(parseColor(node.optString("color", "#f0f0f0"), 0xfff0f0f0));
        e.setHintTextColor(0xff8a8a8a);
        applyBox(e, node);

        // Commit on every keystroke: the state is the only model an app has,
        // and a lost edit because the user left the field is worse than an
        // extra SharedPreferences write.
        e.addTextChangedListener(new android.text.TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int a, int b, int c) {}
            @Override public void onTextChanged(CharSequence s, int a, int b, int c) {}
            @Override public void afterTextChanged(android.text.Editable s) {
                if (bind.isEmpty()) return;
                try {
                    state.put(bind, s.toString());
                } catch (Exception ignored) {
                    return;
                }
                if (onChange != null) onChange.run();
            }
        });
        return e;
    }

    private CheckBox check(JSONObject node) {
        CheckBox c = new CheckBox(ctx);
        c.setText(interpolate(node.optString("text", "")));
        final String bind = node.optString("bind", "");
        if (!bind.isEmpty()) c.setChecked(state.optBoolean(bind, false));
        c.setTextColor(parseColor(node.optString("color", "#e8e8e8"), 0xffe8e8e8));
        applyBox(c, node);
        c.setOnCheckedChangeListener((v, checked) -> {
            if (bind.isEmpty()) return;
            try {
                state.put(bind, checked);
            } catch (Exception ignored) {
                return;
            }
            if (onChange != null) onChange.run();
        });
        return c;
    }

    private View list(JSONObject node) {
        LinearLayout box = new LinearLayout(ctx);
        box.setOrientation(LinearLayout.VERTICAL);
        applyBox(box, node);
        String bind = node.optString("bind", "");
        JSONArray items = bind.isEmpty() ? null : state.optJSONArray(bind);
        JSONObject template = node.optJSONObject("item");
        if (items == null || template == null) return box;
        for (int i = 0; i < items.length(); i++) {
            Object item = items.opt(i);
            JSONObject one = substitute(template, item);
            View child = build(one);
            if (child == null) continue;
            box.addView(child, new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT));
        }
        return box;
    }

    private View spacer(JSONObject node) {
        Space s = new Space(ctx);
        int h = dip((float) node.optDouble("size", 8));
        s.setLayoutParams(new LinearLayout.LayoutParams(1, h));
        return s;
    }

    private View divider() {
        View v = new View(ctx);
        v.setBackgroundColor(0xff2a2a2a);
        v.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dip(1)));
        return v;
    }

    // ── shared attributes ─────────────────────────────────────────────

    private void applyBox(View v, JSONObject node) {
        int pad = dip((float) node.optDouble("pad", 0));
        if (pad > 0) v.setPadding(pad, pad, pad, pad);
        else {
            int l = dip((float) node.optDouble("padLeft", 0));
            int t = dip((float) node.optDouble("padTop", 0));
            int r = dip((float) node.optDouble("padRight", 0));
            int b = dip((float) node.optDouble("padBottom", 0));
            if ((l | t | r | b) != 0) v.setPadding(l, t, r, b);
        }
        // A calculator's keys are square-ish slabs, not the platform's 48dp
        // button: minHeight is what lets a row of weights fill the screen.
        int minH = dip((float) node.optDouble("minHeight", 0));
        if (minH > 0) v.setMinimumHeight(minH);
        if (node.has("align") && v instanceof TextView) {
            // A readout is right-aligned and bottom-anchored; a label is not.
            String a = node.optString("align", "");
            int g = ((TextView) v).getGravity();
            if ("right".equals(a)) g = (g & ~Gravity.HORIZONTAL_GRAVITY_MASK) | Gravity.END;
            else if ("center".equals(a)) g = (g & ~Gravity.HORIZONTAL_GRAVITY_MASK) | Gravity.CENTER_HORIZONTAL;
            else if ("left".equals(a)) g = (g & ~Gravity.HORIZONTAL_GRAVITY_MASK) | Gravity.START;
            ((TextView) v).setGravity(g);
        }
        if (node.has("gap") && v instanceof LinearLayout) {
            int gap = dip((float) node.optDouble("gap", 0));
            LinearLayout ll = (LinearLayout) v;
            ll.setShowDividers(LinearLayout.SHOW_DIVIDER_MIDDLE);
            ll.setDividerDrawable(new GapDrawable(gap, ll.getOrientation()));
        }
        String bg = node.optString("bg", "");
        if (!bg.isEmpty()) {
            GradientDrawable d = new GradientDrawable();
            d.setColor(parseColor(bg, 0x00000000));
            float radius = (float) node.optDouble("radius", 0);
            if (radius > 0) d.setCornerRadius(dip(radius));
            v.setBackground(d);
        }
    }

    /** A text view whose contents follow a state key lives here: the renderer
     *  is re-run on every change, so reading once is enough, but a node with
     *  {@code bind} and no {@code text} takes state as its text. */
    private void bindText(TextView tv, JSONObject node) {
        String bind = node.optString("bind", "");
        if (bind.isEmpty()) return;
        String cur = state.optString(bind, "");
        if (!node.has("text")) tv.setText(cur);
    }

    /** Register a text view under each state key its template shows, so a
     *  change to that key repaints this one view and nothing else. */
    private void watchLive(TextView tv, String template) {
        if (template == null || template.indexOf('{') < 0) return;
        liveTemplates.put(tv, template);
        for (int i = 0; i < template.length(); i++) {
            if (template.charAt(i) != '{') continue;
            int end = template.indexOf('}', i + 1);
            if (end < 0) break;
            String token = template.substring(i + 1, end);
            int colon = token.indexOf(':');
            String key = colon < 0 ? token : token.substring(0, colon);
            if (key.isEmpty()) continue;
            List<TextView> list = liveViews.get(key);
            if (list == null) {
                list = new ArrayList<>();
                liveViews.put(key, list);
            }
            if (!list.contains(tv)) list.add(tv);
            i = end;
        }
    }

    // ── actions ───────────────────────────────────────────────────────

    private void runAction(JSONObject action) {
        String doWhat = action.optString("do", "");
        String key = action.optString("key", "");
        boolean changed = false;
        try {
            switch (doWhat) {
                case "set":
                    if (!key.isEmpty()) {
                        state.put(key, action.opt("value"));
                        changed = true;
                    }
                    break;
                case "toggle":
                    if (!key.isEmpty()) {
                        state.put(key, !state.optBoolean(key, false));
                        changed = true;
                    }
                    break;
                case "append": {
                    if (key.isEmpty()) break;
                    JSONArray arr = state.optJSONArray(key);
                    if (arr == null) arr = new JSONArray();
                    // A string value is a template like any other text: this
                    // is how "记一圈" stores what the clock reads right now.
                    Object v = action.opt("value");
                    arr.put(v instanceof String ? interpolate((String) v) : v);
                    state.put(key, arr);
                    changed = true;
                    break;
                }
                case "clear":
                    if (key.isEmpty()) break;
                    JSONArray arr = state.optJSONArray(key);
                    state.put(key, arr != null ? new JSONArray() : "");
                    changed = true;
                    break;
                case "concat": {
                    // Append to a string: a calculator's digit keys, a search
                    // box's history, anything typed key by key. `replaceIf`
                    // names the current values that the new text replaces
                    // instead of extending — a calculator's leading "0", or
                    // the "Error" left by a failed eval.
                    if (key.isEmpty()) break;
                    String cur = state.optString(key, "");
                    String add = action.has("value")
                            ? String.valueOf(action.opt("value"))
                            : interpolate(action.optString("text", ""));
                    String replaceIf = action.optString("replaceIf", "");
                    boolean replace = false;
                    if (!replaceIf.isEmpty()) {
                        for (String one : replaceIf.split(","))
                            if (one.trim().equals(cur)) replace = true;
                    }
                    if (replace) {
                        // "0" + "(" must be "(", not "0(": the seed value is
                        // not something the user typed.
                        state.put(key, add);
                    } else {
                        state.put(key, cur + add);
                    }
                    changed = true;
                    break;
                }
                case "back": {
                    if (key.isEmpty()) break;
                    String cur = state.optString(key, "");
                    if (!cur.isEmpty()) state.put(key, cur.substring(0, cur.length() - 1));
                    changed = true;
                    break;
                }
                case "eval": {
                    // Arithmetic on a state string, result written back (or to
                    // "into"). A prior answer ("Error") is replaced, not
                    // extended: pressing = twice must not grow the text.
                    if (key.isEmpty()) break;
                    String into = action.optString("into", key);
                    String src = state.optString(key, "");
                    String res;
                    try {
                        res = ExprEval.formatNumber(ExprEval.eval(src));
                    } catch (RuntimeException e) {
                        res = "Error";
                    }
                    state.put(into.isEmpty() ? key : into, res);
                    changed = true;
                    break;
                }
                case "toast":
                    android.widget.Toast
                            .makeText(ctx, interpolate(action.optString("text", "")),
                                    android.widget.Toast.LENGTH_SHORT)
                            .show();
                    break;
                /* ── the device ──────────────────────────────────────
                 * A spec is data, so these are the only doors onto the
                 * platform: each names a source and a state key. All of
                 * them are asynchronous or instant, and none of them
                 * blocks the main thread. */
                case "read": {
                    // One value from the device, right now: battery,
                    // network, model, uptime, brightness, rotation…
                    if (key.isEmpty()) break;
                    String what = action.optString("from", "");
                    state.put(key, device.read(what.isEmpty() ? key : what));
                    changed = true;
                    break;
                }
                case "sensor": {
                    // Continuous: every change of the named sensor lands in
                    // `key` and repaints only the views that show it.
                    if (key.isEmpty()) break;
                    device.watchSensor(action.optString("sensor", action.optString("from", "")),
                            key, () -> repaint(key));
                    // The first value arrives on the sensor thread; nothing
                    // about the tree changes until then.
                    break;
                }
                case "vibrate":
                    device.vibrate(action.optInt("ms", 60));
                    break;
                case "fetch": {
                    // GET a URL into `key`. The reply comes back on a worker
                    // thread and is written with a post (see ForgeDevice), so
                    // there is no rebuild here and no blocking.
                    String url = interpolate(action.optString("url", ""));
                    if (url.isEmpty() || key.isEmpty()) break;
                    device.fetch(url, key, () -> repaint(key));
                    break;
                }
                case "open": {
                    // A URL in the platform's browser — how a forged app
                    // links out without being a web view.
                    String url = interpolate(action.optString("url", ""));
                    if (url.isEmpty()) break;
                    try {
                        Intent i = new Intent(Intent.ACTION_VIEW, Uri.parse(url));
                        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                        ctx.startActivity(i);
                    } catch (Exception e) {
                        android.util.Log.w("Forge", "cannot open " + url, e);
                    }
                    break;
                }
                case "share": {
                    // The system share sheet, with the text as the payload.
                    String text = interpolate(action.optString("text", ""));
                    Intent i = new Intent(Intent.ACTION_SEND);
                    i.setType("text/plain");
                    i.putExtra(Intent.EXTRA_TEXT, text);
                    i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                    try {
                        ctx.startActivity(Intent.createChooser(i, null)
                                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
                    } catch (Exception e) {
                        android.util.Log.w("Forge", "cannot share", e);
                    }
                    break;
                }
                case "lua": {
                    // A real script, for the part a declarative screen
                    // cannot express: the state goes in as the `state`
                    // table, the return value comes back as JSON. A table
                    // is applied key by key (the natural "compute these
                    // fields"); anything else lands in `key`, or in `into`
                    // when the spec names one. The engine is sandboxed and
                    // budgeted — see app/shell/jni/forge_lua.c — and a
                    // chunk that fails writes "error: ..." into the key
                    // rather than taking the screen down.
                    String code = action.optString("code", "");
                    if (code.isEmpty()) break;
                    String res = ForgeLua.run(state.toString(), code);
                    String into = action.optString("into", key);
                    if (res.startsWith("error: ")) {
                        android.util.Log.w("Forge", "lua: " + res);
                        if (!into.isEmpty()) state.put(into, res);
                        changed = true;
                        break;
                    }
                    Object parsed;
                    try {
                        parsed = new JSONTokener(res).nextValue();
                    } catch (Exception e) {
                        // Not even JSON: keep the text, it is all we have.
                        parsed = res;
                    }
                    if (parsed instanceof JSONObject && into.isEmpty()) {
                        JSONObject o = (JSONObject) parsed;
                        for (Iterator<String> it = o.keys(); it.hasNext(); ) {
                            String k = it.next();
                            state.put(k, o.opt(k));
                        }
                    } else if (!into.isEmpty()) {
                        state.put(into, parsed);
                    } else {
                        // No key and not a table: nowhere to put the value.
                        // State is the only channel, so this is a spec bug.
                        android.util.Log.w("Forge", "lua: scalar result with no key");
                    }
                    changed = true;
                    break;
                }
                case "uninstall": {
                    // The platform's own remove dialog. A forged app cannot
                    // delete itself silently — the package manager has no
                    // such API — and a silent one would be a malware
                    // primitive; the user confirming is the whole point.
                    Intent i = new Intent(Intent.ACTION_DELETE,
                            Uri.parse("package:" + ctx.getPackageName()));
                    i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                    try {
                        ctx.startActivity(i);
                    } catch (Exception e) {
                        android.util.Log.w("Forge", "cannot open the uninstaller", e);
                    }
                    break;
                }
                default:
                    // An unknown action is a spec bug, not a crash.
                    android.util.Log.w("Forge", "unknown action: " + doWhat);
                    break;
            }
        } catch (Exception e) {
            android.util.Log.w("Forge", "action failed: " + doWhat, e);
        }
        if (changed && onChange != null) onChange.run();
        if (changed) syncClockAnchor();
        if (changed && host != null) renderInto(host);
    }

    /** After an action: a clock that was just started has no "previous
     *  instant", so its anchor is taken here instead of on the next tick —
     *  otherwise every start would lose the first `every` milliseconds. */
    private void syncClockAnchor() {
        if (tickSpec == null || !ticking) return;
        if (isRunning()) {
            if (lastStamp == 0) lastStamp = SystemClock.elapsedRealtime();
        } else {
            lastStamp = 0;
        }
    }

    // ── text substitution ─────────────────────────────────────────────

    /** Replace {@code {key}} and {@code {key:format}} with the state's value,
     *  one level deep.
     *
     * <p>A format is what makes a number readable without arithmetic in a
     * spec: a clock counts milliseconds, and {@code {elapsed:ms}} is the
     * only way the DSL can show {@code 00:05.3} from that. Unknown formats
     * print the raw value, so a typo degrades to a number instead of to
     * nothing.
     *
     * <pre>
     *   {ms:ms}  mm:ss.d (h:mm:ss.d past an hour)   "00:05.3"
     *   {ms:s}   whole seconds                      "5"
     *   {ms:d}   seconds with one decimal           "5.3"
     * </pre> */
    private String interpolate(String s) {
        if (s == null || s.indexOf('{') < 0) return s;
        StringBuilder out = new StringBuilder(s.length() + 16);
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c != '{') {
                out.append(c);
                continue;
            }
            int end = s.indexOf('}', i + 1);
            if (end < 0) {
                out.append(s.substring(i));
                break;
            }
            String token = s.substring(i + 1, end);
            int colon = token.indexOf(':');
            String key = colon < 0 ? token : token.substring(0, colon);
            String fmt = colon < 0 ? "" : token.substring(colon + 1).trim();
            Object v = state.opt(key);
            if (v == null || v == JSONObject.NULL) out.append("");
            else if (!fmt.isEmpty()) out.append(formatValue(v, fmt));
            else out.append(String.valueOf(v));
            i = end;
        }
        return out.toString();
    }

    /** One value, as {@link #interpolate} asked for it. A format only means
     *  something for a number; anything else is shown as it is. */
    private static String formatValue(Object v, String fmt) {
        long ms;
        if (v instanceof Number) ms = ((Number) v).longValue();
        else {
            try {
                ms = Long.parseLong(String.valueOf(v).trim());
            } catch (NumberFormatException e) {
                return String.valueOf(v);
            }
        }
        if ("ms".equals(fmt)) {
            long whole = ms < 0 ? 0 : ms;
            long tenths = (whole % 1000) / 100;
            long secs = whole / 1000;
            long h = secs / 3600, m = (secs / 60) % 60, sec = secs % 60;
            // A negative countdown can only reach here from a spec that
            // started `into` above `total`; clamping beats "-1:59".
            if (h > 0)
                return String.format(Locale.US, "%d:%02d:%02d.%d", h, m, sec, tenths);
            return String.format(Locale.US, "%02d:%02d.%d", m, sec, tenths);
        }
        if ("s".equals(fmt)) {
            long whole = ms < 0 ? 0 : ms;
            return Long.toString(whole / 1000);
        }
        if ("d".equals(fmt)) {
            long whole = ms < 0 ? 0 : ms;
            return String.format(Locale.US, "%d.%d", whole / 1000, (whole % 1000) / 100);
        }
        return String.valueOf(v);
    }

    /** A list item's template with {@code {field}} bound to the item itself
     *  rather than to the app state: a repeated row has to see its own data. */
    private JSONObject substitute(JSONObject template, Object item) {
        try {
            JSONObject copy = new JSONObject(template.toString());
            if (item instanceof JSONObject) {
                JSONObject obj = (JSONObject) item;
                for (Iterator<String> it = obj.keys(); it.hasNext(); ) {
                    String k = it.next();
                    String marker = "{" + k + "}";
                    rewriteStrings(copy, marker, String.valueOf(obj.opt(k)));
                }
            } else {
                rewriteStrings(copy, "{item}", String.valueOf(item));
                rewriteStrings(copy, "{}", String.valueOf(item));
            }
            return copy;
        } catch (Exception e) {
            return template;
        }
    }

    private void rewriteStrings(Object node, String marker, String value) {
        if (node instanceof JSONObject) {
            JSONObject o = (JSONObject) node;
            List<String> keys = new ArrayList<>();
            for (Iterator<String> it = o.keys(); it.hasNext(); ) keys.add(it.next());
            for (String k : keys) {
                Object v = o.opt(k);
                if (v instanceof String) {
                    String s = (String) v;
                    if (s.contains(marker)) {
                        try {
                            o.put(k, s.replace(marker, value));
                        } catch (Exception ignored) {
                        }
                    }
                } else {
                    rewriteStrings(v, marker, value);
                }
            }
        } else if (node instanceof JSONArray) {
            JSONArray a = (JSONArray) node;
            for (int i = 0; i < a.length(); i++) {
                Object v = a.opt(i);
                if (v instanceof String) {
                    String s = (String) v;
                    if (s.contains(marker)) {
                        try {
                            a.put(i, s.replace(marker, value));
                        } catch (Exception ignored) {
                        }
                    }
                } else {
                    rewriteStrings(v, marker, value);
                }
            }
        }
    }

    // ── helpers ───────────────────────────────────────────────────────

    private int dip(float dp) {
        float density = ctx.getResources().getDisplayMetrics().density;
        return Math.round(dp * density);
    }

    private static int parseColor(String s, int fallback) {
        if (s == null || s.isEmpty()) return fallback;
        try {
            return Color.parseColor(s);
        } catch (IllegalArgumentException e) {
            return fallback;
        }
    }

    /** The gap between column/row children, drawn as a divider of empty space:
     *  LinearLayout has no gap property, and a Space child per pair would
     *  change the tree the spec describes. */
    private static final class GapDrawable extends android.graphics.drawable.Drawable {
        private final int size;
        private final int orientation;

        GapDrawable(int size, int orientation) {
            this.size = size;
            this.orientation = orientation;
        }

        @Override public void draw(android.graphics.Canvas canvas) {}

        @Override public void setAlpha(int alpha) {}

        @Override public void setColorFilter(android.graphics.ColorFilter cf) {}

        @Override public int getOpacity() { return android.graphics.PixelFormat.TRANSLUCENT; }

        @Override public int getIntrinsicWidth() {
            return orientation == LinearLayout.HORIZONTAL ? size : -1;
        }

        @Override public int getIntrinsicHeight() {
            return orientation == LinearLayout.VERTICAL ? size : -1;
        }
    }
}
