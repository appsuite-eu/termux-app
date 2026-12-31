package com.termux.terminal;

import java.text.Normalizer;

/**
 * Exports the terminal's character grid, cell by cell, for a screen reader that renders it itself, as
 * a braille terminal does: what counts there is the column each character is in, which a plain text of
 * the screen does not give.
 * <p>
 * The layout of the exported array is the one of {@code afc_screen_block} in afc_chan_abi.h: {@link #META_INTS}
 * ints of metadata, then two ints per cell (Unicode code point, attributes).
 */
public final class TerminalScreenGrid {

    public static final int META_INTS = 16;

    public static final int SCREEN_CURSOR_VISIBLE = 1;
    public static final int SCREEN_ALTERNATE = 1 << 1;
    public static final int SCREEN_MOUSE = 1 << 2;

    public static final int CELL_BOLD = 1;
    public static final int CELL_ITALIC = 1 << 1;
    public static final int CELL_UNDERLINE = 1 << 2;
    public static final int CELL_BLINK = 1 << 3;
    public static final int CELL_INVERSE = 1 << 4;
    public static final int CELL_INVISIBLE = 1 << 5;
    public static final int CELL_STRIKE = 1 << 6;
    public static final int CELL_DIM = 1 << 7;
    public static final int CELL_FG_DEFAULT = 1 << 8;
    public static final int CELL_BG_DEFAULT = 1 << 9;
    public static final int CELL_WIDE_TAIL = 1 << 10;
    public static final int CELL_WRAPPED = 1 << 11;

    private TerminalScreenGrid() {
    }

    /** Number of ints {@link #export} writes for a screen of this size. */
    public static int length(TerminalEmulator emulator) {
        return META_INTS + emulator.mRows * emulator.mColumns * 2;
    }

    /**
     * Writes the grid into {@code out}, which must hold {@link #length} ints. To be called on the thread
     * that runs the emulator.
     *
     * @param sequence number of this publication.
     * @param layoutId identifies the numbering of lines, see {@code afc_screen_block.layout_id}.
     * @param viewTop  absolute number of the first line to export, or null for the live screen. It is
     *                 brought back into the lines that exist.
     */
    public static void export(TerminalEmulator emulator, long sequence, int layoutId, Long viewTop, int[] out) {
        TerminalBuffer screen = emulator.getScreen();
        int rows = emulator.mRows, columns = emulator.mColumns;
        int history = emulator.isAlternateBufferActive() ? 0 : screen.getActiveTranscriptRows();
        long liveTop = emulator.getLiveTopLine();
        long top = viewTop == null ? liveTop : Math.max(liveTop - history, Math.min(liveTop, viewTop));

        int flags = 0;
        if (emulator.isCursorEnabled()) flags |= SCREEN_CURSOR_VISIBLE;
        if (emulator.isAlternateBufferActive()) flags |= SCREEN_ALTERNATE;
        if (emulator.isMouseTrackingActive()) flags |= SCREEN_MOUSE;

        putLong(out, 0, sequence);
        out[2] = rows;
        out[3] = columns;
        out[4] = emulator.getCursorRow();
        out[5] = emulator.getCursorCol();
        out[6] = flags;
        out[7] = layoutId;
        putLong(out, 8, liveTop);
        putLong(out, 10, top);
        out[12] = history;
        out[13] = 0; // Capacity, filled by the native side.
        out[14] = 0;
        out[15] = 0;

        int firstRow = (int) (top - liveTop);
        for (int row = 0; row < rows; row++) {
            exportRow(screen.mLines[screen.externalToInternalRow(firstRow + row)], columns, out,
                META_INTS + row * columns * 2);
        }
    }

    private static void putLong(int[] out, int index, long value) {
        out[index] = (int) value; // Little endian, as the ABI requires.
        out[index + 1] = (int) (value >>> 32);
    }

    private static void exportRow(TerminalRow line, int columns, int[] out, int offset) {
        if (line == null) {
            for (int column = 0; column < columns; column++) {
                out[offset + column * 2] = ' ';
                out[offset + column * 2 + 1] = CELL_FG_DEFAULT | CELL_BG_DEFAULT;
            }
            return;
        }
        final char[] text = line.mText;
        final int used = line.getSpaceUsed();
        int column = 0;
        int last = -1; // Column of the last base character, that combining ones apply to.
        for (int i = 0; i < used && column <= columns; ) {
            char c = text[i++];
            int codePoint = Character.isHighSurrogate(c) && i < used ? Character.toCodePoint(c, text[i++]) : c;
            int width = WcWidth.width(codePoint);
            if (width <= 0) {
                if (last >= 0) out[offset + last * 2] = combine(out[offset + last * 2], codePoint);
                continue;
            }
            if (column >= columns) break;
            last = column;
            long style = line.getStyle(column);
            boolean bitmap = TextStyle.isTerminalBitmap(style);
            int attributes = bitmap ? CELL_FG_DEFAULT | CELL_BG_DEFAULT : attributes(style);
            out[offset + column * 2] = codePoint;
            out[offset + column * 2 + 1] = attributes;
            column++;
            for (int tail = 1; tail < width && column < columns; tail++, column++) {
                out[offset + column * 2] = 0;
                out[offset + column * 2 + 1] = attributes | CELL_WIDE_TAIL;
            }
        }
        for (; column < columns; column++) {
            out[offset + column * 2] = ' ';
            out[offset + column * 2 + 1] = attributes(line.getStyle(column));
        }
        if (line.mLineWrap) out[offset + columns * 2 - 1] |= CELL_WRAPPED;
    }

    /** The single character for {@code base} followed by a combining one, or {@code base} if there is none. */
    private static int combine(int base, int combining) {
        if (combining < 0x300) return base;
        String composed = Normalizer.normalize(
            new StringBuilder().appendCodePoint(base).appendCodePoint(combining), Normalizer.Form.NFC);
        return composed.codePointCount(0, composed.length()) == 1 ? composed.codePointAt(0) : base;
    }

    private static int attributes(long style) {
        int effect = TextStyle.decodeEffect(style);
        // The seven first effects have the same bits in both.
        int result = effect & 0x7f;
        if ((effect & TextStyle.CHARACTER_ATTRIBUTE_DIM) != 0) result |= CELL_DIM;
        int fore = TextStyle.decodeForeColor(style), back = TextStyle.decodeBackColor(style);
        if (fore == TextStyle.COLOR_INDEX_FOREGROUND) result |= CELL_FG_DEFAULT;
        else result |= colorIndex(fore) << 16;
        if (back == TextStyle.COLOR_INDEX_BACKGROUND) result |= CELL_BG_DEFAULT;
        else result |= colorIndex(back) << 24;
        return result;
    }

    /** The 256-colour palette index of a colour, the nearest in the 6x6x6 cube for a 24-bit one. */
    private static int colorIndex(int color) {
        if ((color & 0xff000000) != 0xff000000) return color & 0xff;
        return 16 + 36 * cube((color >> 16) & 0xff) + 6 * cube((color >> 8) & 0xff) + cube(color & 0xff);
    }

    private static int cube(int component) {
        return component < 48 ? 0 : component < 115 ? 1 : (component - 35) / 40;
    }

}
