package xyz.whcself.hermit.shell;

import java.util.ArrayList;
import java.util.List;

/**
 * A four-function calculator's expression evaluator: {@code + - * / ( )} and
 * decimal numbers, evaluated left to right with the usual precedence.
 *
 * <p>It exists because a forged app has no JavaScript engine and no
 * interpreter — the spec is data, and {@code {"do":"eval"}} is the one place a
 * spec can ask for arithmetic. That makes this class the whole "programming"
 * surface of a calculator app: about a hundred lines that cannot allocate a
 * network connection, read a file or touch the state except through the value
 * it returns.
 *
 * <p>Deliberately not a general expression language: no variables, no
 * functions, no exponent operator. Every one of those would be a feature a
 * spec could not express anyway, and each one is a way for a hand-written spec
 * to hang the render thread.
 */
final class ExprEval {

    private ExprEval() {}

    /** Evaluate {@code src}. Throws IllegalArgumentException on bad input. */
    static double eval(String src) {
        Parser p = new Parser(tokenize(src));
        double v = p.expr();
        if (!p.done()) throw new IllegalArgumentException("trailing input");
        if (Double.isNaN(v) || Double.isInfinite(v))
            throw new IllegalArgumentException("not a finite number");
        return v;
    }

    /** A result as the calculator shows it: no ".0" on integers, at most 10
     *  decimals, and no exponent notation (a 7-key calculator has no way to
     *  type one back in). */
    static String formatNumber(double v) {
        if (v == Math.rint(v) && Math.abs(v) < 1e15) {
            return String.valueOf((long) v);
        }
        String s = String.format(java.util.Locale.US, "%.10f", v);
        // trim trailing zeros, then a trailing dot
        int end = s.length();
        while (end > 0 && s.charAt(end - 1) == '0') end--;
        if (end > 0 && s.charAt(end - 1) == '.') end--;
        if (end == 0) return "0";
        return s.substring(0, end);
    }

    // ── tokens ────────────────────────────────────────────────────────

    private static List<String> tokenize(String s) {
        List<String> out = new ArrayList<>();
        int i = 0, n = s.length();
        while (i < n) {
            char c = s.charAt(i);
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                i++;
                continue;
            }
            if (c == '×' || c == 'x' || c == '*') {
                out.add("*");
                i++;
                continue;
            }
            if (c == '÷' || c == '/') {
                out.add("/");
                i++;
                continue;
            }
            if (c == '−' || c == '-') {
                out.add("-");
                i++;
                continue;
            }
            if (c == '＋' || c == '+') {
                out.add("+");
                i++;
                continue;
            }
            if (c == '(' || c == ')') {
                out.add(String.valueOf(c));
                i++;
                continue;
            }
            if (c == '.' || (c >= '0' && c <= '9')) {
                int start = i;
                int dots = 0;
                while (i < n && (s.charAt(i) == '.' || (s.charAt(i) >= '0' && s.charAt(i) <= '9'))) {
                    if (s.charAt(i) == '.' && ++dots > 1)
                        throw new IllegalArgumentException("two dots");
                    i++;
                }
                out.add(s.substring(start, i));
                continue;
            }
            throw new IllegalArgumentException("bad character: " + c);
        }
        return out;
    }

    // ── recursive descent ─────────────────────────────────────────────

    private static final class Parser {
        private final List<String> t;
        private int i;

        Parser(List<String> tokens) {
            this.t = tokens;
        }

        boolean done() {
            return i >= t.size();
        }

        /** expr := term (('+'|'-') term)* */
        double expr() {
            double v = term();
            while (!done()) {
                String op = t.get(i);
                if (!op.equals("+") && !op.equals("-")) break;
                i++;
                double r = term();
                v = op.equals("+") ? v + r : v - r;
            }
            return v;
        }

        /** term := unary (('*'|'/') unary)* */
        private double term() {
            double v = unary();
            while (!done()) {
                String op = t.get(i);
                if (!op.equals("*") && !op.equals("/")) break;
                i++;
                double r = unary();
                if (op.equals("/")) {
                    if (r == 0) throw new IllegalArgumentException("division by zero");
                    v /= r;
                } else {
                    v *= r;
                }
            }
            return v;
        }

        /** unary := '-' unary | primary */
        private double unary() {
            if (!done() && t.get(i).equals("-")) {
                i++;
                return -unary();
            }
            if (!done() && t.get(i).equals("+")) {
                i++;
                return unary();
            }
            return primary();
        }

        /** primary := number | '(' expr ')' */
        private double primary() {
            if (done()) throw new IllegalArgumentException("unexpected end");
            String tok = t.get(i);
            if (tok.equals("(")) {
                i++;
                double v = expr();
                if (done() || !t.get(i).equals(")"))
                    throw new IllegalArgumentException("missing )");
                i++;
                return v;
            }
            if (tok.equals(")")) throw new IllegalArgumentException("unexpected )");
            i++;
            try {
                return Double.parseDouble(tok);
            } catch (NumberFormatException e) {
                throw new IllegalArgumentException("not a number: " + tok);
            }
        }
    }
}
