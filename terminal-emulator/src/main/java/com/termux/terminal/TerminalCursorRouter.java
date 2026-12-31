package com.termux.terminal;

/**
 * Brings the program's cursor to a cell of the screen by typing arrow keys, as the cursor routing keys
 * of a braille display ask for. A terminal cannot move a program's cursor, it can only ask the program
 * and look at what happens, so this works in steps: send the keys that should be enough, wait for the
 * screen to settle, look where the cursor went, and go on as long as it gets closer.
 * <p>
 * Up and down are only sent to full-screen programs. At a shell prompt they recall another command
 * and would lose the one being typed; there, only the line being edited can be reached, including the
 * rows it wraps on.
 * <p>
 * All calls are made on the thread that runs the emulator.
 */
public final class TerminalCursorRouter {

    /** How long the cursor must stay still before looking at where it went, in ms. */
    public static final int SETTLE_MS = 60;
    /** How long to wait for the program's first reaction, in ms. */
    public static final int REACT_MS = 400;
    private static final int MAX_STEPS = 12;

    public interface Listener {
        /** Call {@link #onTimeout} after this delay, unless a later call to this method replaces it. */
        void schedule(int delayMs);

        void onFinished(boolean reached);
    }

    private final TerminalEmulator mEmulator;
    private final TerminalOutput mOutput;
    private final Listener mListener;
    private final int mTargetRow, mTargetColumn;
    private boolean mFinished;
    private boolean mRowsDone;
    private int mSteps;
    private int mSentFromRow, mSentFromColumn;
    private int mSeenRow, mSeenColumn;

    public TerminalCursorRouter(TerminalEmulator emulator, TerminalOutput output, int targetRow, int targetColumn,
                                Listener listener) {
        mEmulator = emulator;
        mOutput = output;
        mTargetRow = targetRow;
        mTargetColumn = targetColumn;
        mListener = listener;
    }

    public void start() {
        if (mTargetRow < 0 || mTargetRow >= mEmulator.mRows || mTargetColumn < 0 || mTargetColumn >= mEmulator.mColumns) {
            finish(false);
        } else if (mEmulator.isMouseTrackingActive()) {
            // The program handles clicks: that says exactly which cell is meant.
            mEmulator.sendMouseEvent(TerminalEmulator.MOUSE_LEFT_BUTTON, mTargetColumn + 1, mTargetRow + 1, true);
            mEmulator.sendMouseEvent(TerminalEmulator.MOUSE_LEFT_BUTTON, mTargetColumn + 1, mTargetRow + 1, false);
            finish(true);
        } else if (!mEmulator.isAlternateBufferActive() && !sameWrappedLine(mEmulator.getCursorRow(), mTargetRow)) {
            finish(false);
        } else {
            step();
        }
    }

    public boolean isFinished() {
        return mFinished;
    }

    /** Give up without reporting anything: another command came in. */
    public void cancel() {
        mFinished = true;
    }

    /** The screen changed. */
    public void onScreenUpdated() {
        if (mFinished) return;
        int row = mEmulator.getCursorRow(), column = mEmulator.getCursorCol();
        if (row == mSeenRow && column == mSeenColumn) return;
        mSeenRow = row;
        mSeenColumn = column;
        mListener.schedule(SETTLE_MS);
    }

    /** The delay last asked for has elapsed. */
    public void onTimeout() {
        if (mFinished) return;
        int row = mEmulator.getCursorRow(), column = mEmulator.getCursorCol();
        boolean moved = row != mSentFromRow || column != mSentFromColumn;
        if (!mRowsDone && mEmulator.isAlternateBufferActive()) {
            if (Math.abs(mTargetRow - row) >= Math.abs(mTargetRow - mSentFromRow)) mRowsDone = true;
        } else if (!moved || distance(row, column) >= distance(mSentFromRow, mSentFromColumn)) {
            finish(row == mTargetRow && column == mTargetColumn);
            return;
        }
        step();
    }

    private void step() {
        int row = mEmulator.getCursorRow(), column = mEmulator.getCursorCol();
        if (row == mTargetRow && column == mTargetColumn) {
            finish(true);
            return;
        }
        if (++mSteps > MAX_STEPS) {
            finish(false);
            return;
        }
        mSentFromRow = mSeenRow = row;
        mSentFromColumn = mSeenColumn = column;
        if (row == mTargetRow) mRowsDone = true;
        if (mEmulator.isAlternateBufferActive() && !mRowsDone) {
            send(mTargetRow > row ? 'B' : 'A', Math.abs(mTargetRow - row));
        } else if (row == mTargetRow || sameWrappedLine(row, mTargetRow)) {
            int distance = characters(row, column, mTargetRow, mTargetColumn);
            if (distance == 0) { // Second half of a double-width character: the cursor is there already.
                finish(true);
                return;
            }
            send(distance > 0 ? 'C' : 'D', Math.abs(distance));
        } else {
            finish(false);
            return;
        }
        mListener.schedule(REACT_MS);
    }

    private void send(char arrow, int count) {
        String key = (mEmulator.isCursorKeysApplicationMode() ? "\033O" : "\033[") + arrow;
        StringBuilder keys = new StringBuilder(key.length() * count);
        for (int i = 0; i < count; i++) keys.append(key);
        mOutput.write(keys.toString());
    }

    private int distance(int row, int column) {
        return Math.abs((mTargetRow - row) * mEmulator.mColumns + mTargetColumn - column);
    }

    /** How many characters forward (or, negative, back) lead from one cell to another. */
    private int characters(int fromRow, int fromColumn, int toRow, int toColumn) {
        int columns = mEmulator.mColumns;
        int from = fromRow * columns + fromColumn, to = toRow * columns + toColumn;
        int count = 0;
        for (int cell = Math.min(from, to); cell < Math.max(from, to); cell++) {
            if (!isWideTail(cell / columns, cell % columns)) count++;
        }
        // Landing on the second half of a character is landing on that character.
        if (to > from && isWideTail(toRow, toColumn)) count--;
        return to >= from ? count : -count;
    }

    private boolean isWideTail(int row, int column) {
        TerminalBuffer screen = mEmulator.getScreen();
        TerminalRow line = screen.mLines[screen.externalToInternalRow(row)];
        return column > 0 && line != null && line.mHasNonOneWidthOrSurrogateChars && line.isWideTail(column);
    }

    /** Whether two rows show parts of the same line, too long for one row. */
    private boolean sameWrappedLine(int row1, int row2) {
        TerminalBuffer screen = mEmulator.getScreen();
        for (int row = Math.min(row1, row2); row < Math.max(row1, row2); row++) {
            if (!screen.getLineWrap(row)) return false;
        }
        return true;
    }

    private void finish(boolean reached) {
        mFinished = true;
        mListener.onFinished(reached);
    }

}
