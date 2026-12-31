package com.termux.terminal;

public class TerminalCursorRouterTest extends TerminalTestCase implements TerminalCursorRouter.Listener {

    private Boolean mReached;
    private int mDelay;
    private TerminalCursorRouter mRouter;

    @Override
    public void schedule(int delayMs) {
        mDelay = delayMs;
    }

    @Override
    public void onFinished(boolean reached) {
        assertNull(mReached);
        mReached = reached;
    }

    private void route(int row, int column) {
        mReached = null;
        mOutput.getOutputAndClear();
        mRouter = new TerminalCursorRouter(mTerminal, mOutput, row, column, this);
        mRouter.start();
    }

    /** The program answers the keys with these sequences, then the screen settles. */
    private void answer(String output) {
        enterString(output);
        mRouter.onScreenUpdated();
        mRouter.onTimeout();
    }

    public void testShellLine() {
        withTerminalSized(10, 3).enterString("$ echo");
        route(0, 2);
        assertEquals("\033[D\033[D\033[D\033[D", mOutput.getOutputAndClear());
        assertEquals(TerminalCursorRouter.REACT_MS, mDelay);
        enterString("\033[4D");
        mRouter.onScreenUpdated();
        assertEquals(TerminalCursorRouter.SETTLE_MS, mDelay);
        mRouter.onTimeout();
        assertEquals(Boolean.TRUE, mReached);
    }

    public void testShellNeverSendsUpOrDown() {
        withTerminalSized(10, 3).enterString("one\r\n$ two");
        route(0, 1);
        assertEquals("", mOutput.getOutputAndClear());
        assertEquals(Boolean.FALSE, mReached);
    }

    public void testShellWrappedLine() {
        withTerminalSized(4, 3).enterString("$ abcdef");
        // Cursor on the last column, waiting to wrap: (1, 3).
        route(0, 2);
        assertEquals("\033[D\033[D\033[D\033[D\033[D", mOutput.getOutputAndClear());
        answer("\033[1;3H");
        assertEquals(Boolean.TRUE, mReached);
    }

    public void testShellStopsAtPrompt() {
        withTerminalSized(10, 3).enterString("$ ab");
        route(0, 0);
        // The shell cannot go left of its prompt.
        answer("\033[2D");
        assertNull(mReached);
        mRouter.onTimeout();
        assertEquals(Boolean.FALSE, mReached);
    }

    public void testNoReaction() {
        withTerminalSized(10, 3).enterString("$ ab");
        route(0, 2);
        mRouter.onTimeout();
        assertEquals(Boolean.FALSE, mReached);
    }

    public void testWideCharactersCountOnce() {
        withTerminalSized(10, 3).enterString("\u679D\u679Dab");
        route(0, 0);
        assertEquals("\033[D\033[D\033[D\033[D", mOutput.getOutputAndClear());
        enterString("\033[H");
        route(0, 5);
        assertEquals("\033[C\033[C\033[C", mOutput.getOutputAndClear());
    }

    public void testFullScreenProgram() {
        withTerminalSized(10, 4).enterString("\033[?1049h\033[?1h\033[Habcdef\r\nx\r\nabcdef\033[1;6H");
        route(2, 3);
        assertEquals("\033OB\033OB", mOutput.getOutputAndClear());
        answer("\033[3;6H");
        assertEquals("\033OD\033OD", mOutput.getOutputAndClear());
        answer("\033[3;4H");
        assertEquals(Boolean.TRUE, mReached);
    }

    public void testFullScreenProgramLongLines() {
        // One "down" goes over a line shown on two rows: a second look is needed.
        withTerminalSized(10, 6).enterString("\033[?1049h\033[H");
        route(2, 0);
        assertEquals("\033[B\033[B", mOutput.getOutputAndClear());
        answer("\033[4;1H");
        assertEquals("\033[A", mOutput.getOutputAndClear());
        answer("\033[3;1H");
        assertEquals(Boolean.TRUE, mReached);
    }

    public void testMouse() {
        withTerminalSized(10, 4).enterString("\033[?1049h\033[?1000h\033[?1006h");
        route(2, 3);
        assertEquals("\033[<0;4;3M\033[<0;4;3m", mOutput.getOutputAndClear());
        assertEquals(Boolean.TRUE, mReached);
    }

    public void testOutOfScreen() {
        withTerminalSized(10, 4);
        route(-1, 3);
        assertEquals(Boolean.FALSE, mReached);
    }

}
