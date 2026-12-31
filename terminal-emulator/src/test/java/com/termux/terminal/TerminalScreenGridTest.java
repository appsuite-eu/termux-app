package com.termux.terminal;

public class TerminalScreenGridTest extends TerminalTestCase {

    private int[] export(Long viewTop) {
        int[] out = new int[TerminalScreenGrid.length(mTerminal)];
        TerminalScreenGrid.export(mTerminal, 7, 3, viewTop, out);
        return out;
    }

    private String row(int[] out, int row) {
        StringBuilder text = new StringBuilder();
        for (int column = 0; column < out[3]; column++) {
            int codePoint = out[TerminalScreenGrid.META_INTS + (row * out[3] + column) * 2];
            text.appendCodePoint(codePoint == 0 ? '~' : codePoint);
        }
        return text.toString();
    }

    private int attributes(int[] out, int row, int column) {
        return out[TerminalScreenGrid.META_INTS + (row * out[3] + column) * 2 + 1];
    }

    private long top(int[] out) {
        return (out[10] & 0xffffffffL) | ((long) out[11] << 32);
    }

    public void testTextAndCursor() {
        withTerminalSized(6, 3).enterString("ab\r\n cd");
        int[] out = export(null);
        assertEquals(7, out[0]);
        assertEquals(3, out[2]);
        assertEquals(6, out[3]);
        assertEquals(1, out[4]);
        assertEquals(3, out[5]);
        assertEquals(TerminalScreenGrid.SCREEN_CURSOR_VISIBLE, out[6]);
        assertEquals(3, out[7]);
        assertEquals("ab    ", row(out, 0));
        assertEquals(" cd   ", row(out, 1));
        assertEquals("      ", row(out, 2));
    }

    public void testWideAndCombiningCharactersKeepColumns() {
        // A double-width character, an "e" with a combining acute accent, an emoji out of the BMP.
        withTerminalSized(8, 2).enterString("\u679Dx e\u0301y\uD83D\uDE00");
        int[] out = export(null);
        assertEquals("\u679D~x \u00E9y\uD83D\uDE00~", row(out, 0));
        assertEquals(TerminalScreenGrid.CELL_WIDE_TAIL,
            attributes(out, 0, 1) & TerminalScreenGrid.CELL_WIDE_TAIL);
        assertEquals(0, attributes(out, 0, 2) & TerminalScreenGrid.CELL_WIDE_TAIL);
    }

    public void testAttributesAndColors() {
        withTerminalSized(6, 2).enterString("a\033[1;7;31mb\033[0;2;44mc\033[0;38;2;255;0;0md");
        int[] out = export(null);
        int defaults = TerminalScreenGrid.CELL_FG_DEFAULT | TerminalScreenGrid.CELL_BG_DEFAULT;
        assertEquals(defaults, attributes(out, 0, 0));
        assertEquals(TerminalScreenGrid.CELL_BOLD | TerminalScreenGrid.CELL_INVERSE | TerminalScreenGrid.CELL_BG_DEFAULT
            | 1 << 16, attributes(out, 0, 1));
        assertEquals(TerminalScreenGrid.CELL_DIM | TerminalScreenGrid.CELL_FG_DEFAULT | 4 << 24, attributes(out, 0, 2));
        assertEquals(TerminalScreenGrid.CELL_BG_DEFAULT | 196 << 16, attributes(out, 0, 3));
    }

    public void testWrappedRow() {
        withTerminalSized(4, 3).enterString("abcdef\r\ngh");
        int[] out = export(null);
        assertTrue((attributes(out, 0, 3) & TerminalScreenGrid.CELL_WRAPPED) != 0);
        assertEquals(0, attributes(out, 1, 3) & TerminalScreenGrid.CELL_WRAPPED);
    }

    public void testHistoryKeepsLineNumbers() {
        withTerminalSized(4, 2).enterString("l0\r\nl1\r\nl2\r\nl3");
        int[] out = export(null);
        assertEquals(2, top(out));
        assertEquals(2, out[12]);
        assertEquals("l2  ", row(out, 0));
        out = export(1L);
        assertEquals(1, top(out));
        assertEquals("l1  ", row(out, 0));
        enterString("\r\nl4\r\nl5");
        out = export(1L);
        assertEquals("l1  ", row(out, 0));
        // Out of the lines there are: brought back.
        assertEquals(0, top(export(-10L)));
        assertEquals(4, top(export(99L)));
        assertEquals("l4  ", row(export(99L), 0));
    }

    public void testLineNumbersOnceHistoryIsFull() {
        withTerminalSized(4, 2);
        for (int i = 0; i < 150; i++) enterString("n" + i + "\r\n");
        int[] out = export(null);
        assertEquals(149, top(out));
        long oldest = top(out) - out[12];
        assertTrue("n" + oldest, row(export(0L), 0).startsWith("n" + oldest));
        assertTrue(row(export(140L), 0).startsWith("n140"));
    }

    public void testAlternateScreenHasNoHistory() {
        withTerminalSized(4, 2).enterString("l0\r\nl1\r\nl2");
        enterString("\033[?1049h\033[Hx\r\ny\r\nz");
        int[] out = export(0L);
        assertEquals(TerminalScreenGrid.SCREEN_CURSOR_VISIBLE | TerminalScreenGrid.SCREEN_ALTERNATE, out[6]);
        assertEquals(0, out[12]);
        assertEquals(1, top(out));
        assertEquals("y   ", row(out, 0));
        enterString("\033[?1049l");
        assertEquals(1, top(export(null)));
        assertEquals("l1  ", row(export(null), 0));
    }

}
