package com.termux.app.afc;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;

import androidx.annotation.MainThread;
import androidx.annotation.Nullable;

import com.termux.shared.logger.Logger;
import com.termux.terminal.TerminalCursorRouter;
import com.termux.terminal.TerminalEmulator;
import com.termux.terminal.TerminalScreenGrid;
import com.termux.terminal.TerminalSession;
import com.termux.view.TerminalView;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.Random;

import eu.appsuite.a11y.afc.AfcHandle;
import eu.appsuite.a11y.afc.ChannelNative;

/**
 * Shows the terminal in front to a screen reader over the Accessibility Fast Channel, as a grid of
 * characters with its cursor, and carries out what the reader asks: typing, moving the cursor to a
 * cell, showing older lines. With it a braille display works as on a Linux console with BRLTTY.
 * <p>
 * Nothing is exported while no reader has opened the channel, nor while the terminal is not the window
 * in front: the reader is then told to use the normal accessibility of the app.
 */
public final class AfcTerminal {

    private static final String LOG_TAG = "AfcTerminal";

    private static final int EVENT_RING_BYTES = 4 * 1024;
    /** Room for a long paste. Both ring sizes must be powers of two. */
    private static final int COMMAND_RING_BYTES = 256 * 1024;
    private static final int MAX_RECORD_BYTES = 64 * 1024;
    /** Enough for 320 columns by 200 rows. Memory is only used up to the real size of the screen. */
    private static final int SCREEN_CELLS = 64 * 1000;
    /** At most about one publication per frame while a program is printing. */
    private static final int MIN_PUBLISH_INTERVAL_MS = 16;
    private static final int COMMAND_POLL_MS = 1000;

    private static final AfcTerminal INSTANCE = new AfcTerminal();

    public static AfcTerminal getInstance() {
        return INSTANCE;
    }

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final Runnable mPublish = this::publish;
    private final long mBootId = new Random().nextLong();

    // Main thread only.
    @Nullable private TerminalView mView;
    @Nullable private Channel mChannel;
    private long mSequence;
    private long mLastPublishTime;
    private boolean mPublishScheduled;
    private int[] mRecord = new int[0];
    @Nullable private Long mViewTop;
    private int mLayoutId;
    @Nullable private TerminalEmulator mLayoutEmulator;
    private int mLayoutRows, mLayoutColumns;
    private boolean mLayoutAlternate;
    @Nullable private TerminalCursorRouter mRouter;

    private long mNextEpoch = 1;

    private AfcTerminal() {
    }

    /** One opened channel. Its native memory is freed only once the command thread has left it. */
    private final class Channel implements Runnable {
        final long epoch;
        final long handle;
        volatile boolean closed;

        Channel(long epoch, long handle) {
            this.epoch = epoch;
            this.handle = handle;
        }

        @Override
        public void run() {
            while (!closed) {
                byte[] commands = ChannelNative.pollCommands(handle, COMMAND_POLL_MS);
                if (commands != null) mHandler.post(() -> runCommands(this, commands));
            }
            // The main thread stopped using the handle before setting `closed`.
            ChannelNative.destroyWriter(handle);
        }
    }

    /**
     * Opens the channel for a reader, which replaces the previous one if any. The caller has checked
     * that the reader may have it. Can be called from any thread.
     */
    @Nullable
    public AfcHandle open(Context context) {
        long handle = ChannelNative.createTerminalWriter(EVENT_RING_BYTES, COMMAND_RING_BYTES, MAX_RECORD_BYTES,
            SCREEN_CELLS, mBootId);
        if (handle == 0) {
            Logger.logError(LOG_TAG, "The shared memory could not be created");
            return null;
        }
        final Channel channel;
        synchronized (this) {
            channel = new Channel(mNextEpoch++, handle);
        }
        ChannelNative.setEpoch(handle, channel.epoch);
        AfcHandle result;
        try {
            result = new AfcHandle(1, channel.epoch, mBootId, ChannelNative.regionBytes(handle),
                ParcelFileDescriptor.fromFd(ChannelNative.regionFd(handle)),
                ParcelFileDescriptor.fromFd(ChannelNative.efdA2r(handle)),
                ParcelFileDescriptor.fromFd(ChannelNative.efdR2a(handle)));
        } catch (IOException e) {
            Logger.logStackTraceWithMessage(LOG_TAG, "The channel's descriptors could not be shared", e);
            ChannelNative.destroyWriter(handle);
            return null;
        }
        Thread thread = new Thread(channel, "AfcCommands");
        thread.setDaemon(true);
        thread.start();
        mHandler.post(() -> {
            closeChannel();
            mChannel = channel;
            mViewTop = null;
            publish();
        });
        Logger.logInfo(LOG_TAG, "Channel " + channel.epoch + " opened");
        return result;
    }

    /** Closes the channel, if it is still the one with this epoch; 0 closes any. */
    public void close(long epoch) {
        mHandler.post(() -> {
            if (mChannel != null && (epoch == 0 || mChannel.epoch == epoch)) closeChannel();
        });
    }

    @MainThread
    private void closeChannel() {
        if (mRouter != null) mRouter.cancel();
        mRouter = null;
        Channel channel = mChannel;
        mChannel = null;
        if (channel == null) return;
        ChannelNative.setScreenCovered(channel.handle, false);
        ChannelNative.setWriterAlive(channel.handle, false);
        channel.closed = true;
    }

    /** The terminal is now in front, with nothing over it. */
    @MainThread
    public void onTerminalShown(TerminalView view) {
        mView = view;
        mViewTop = null;
        publish();
    }

    /** The terminal is no longer in front. */
    @MainThread
    public void onTerminalHidden(TerminalView view) {
        if (mView != view) return;
        mView = null;
        if (mChannel != null) ChannelNative.setScreenCovered(mChannel.handle, false);
    }

    /** What the terminal shows may have changed. */
    @MainThread
    public void onScreenChanged(TerminalView view) {
        if (view != mView || mChannel == null) return;
        if (mRouter != null) mRouter.onScreenUpdated();
        if (mPublishScheduled) return;
        long wait = mLastPublishTime + MIN_PUBLISH_INTERVAL_MS - SystemClock.uptimeMillis();
        if (wait <= 0) {
            publish();
        } else {
            mPublishScheduled = true;
            mHandler.postDelayed(mPublish, wait);
        }
    }

    @MainThread
    private void publish() {
        mPublishScheduled = false;
        mHandler.removeCallbacks(mPublish);
        if (mChannel == null) return;
        TerminalEmulator emulator = mView == null ? null : mView.mEmulator;
        if (emulator == null || emulator.mRows * emulator.mColumns > SCREEN_CELLS) {
            ChannelNative.setScreenCovered(mChannel.handle, false);
            return;
        }
        mLastPublishTime = SystemClock.uptimeMillis();
        updateLayoutId(emulator);
        int length = TerminalScreenGrid.length(emulator);
        if (mRecord.length < length) mRecord = new int[length];
        TerminalScreenGrid.export(emulator, ++mSequence, mLayoutId, mViewTop, mRecord);
        ChannelNative.publishScreen(mChannel.handle, mRecord, length);
        ChannelNative.setScreenCovered(mChannel.handle, true);
    }

    private void updateLayoutId(TerminalEmulator emulator) {
        boolean alternate = emulator.isAlternateBufferActive();
        if (emulator == mLayoutEmulator && emulator.mRows == mLayoutRows && emulator.mColumns == mLayoutColumns
            && alternate == mLayoutAlternate) return;
        mLayoutEmulator = emulator;
        mLayoutRows = emulator.mRows;
        mLayoutColumns = emulator.mColumns;
        mLayoutAlternate = alternate;
        mLayoutId++;
        mViewTop = null;
        if (mRouter != null) mRouter.cancel();
        mRouter = null;
    }

    @MainThread
    private void runCommands(Channel channel, byte[] commands) {
        if (channel != mChannel || mView == null || mView.mEmulator == null || mView.mTermSession == null) return;
        ByteBuffer buffer = ByteBuffer.wrap(commands).order(ByteOrder.LITTLE_ENDIAN);
        while (buffer.remaining() >= 8) {
            int type = buffer.getShort() & 0xffff;
            buffer.getShort();
            int length = buffer.getInt();
            if (length < 0 || length > buffer.remaining()) return;
            byte[] payload = new byte[length];
            buffer.get(payload);
            try {
                runCommand(type, payload);
            } catch (RuntimeException e) {
                Logger.logStackTraceWithMessage(LOG_TAG, "Command " + type + " failed", e);
            }
            // A key can have closed the session.
            if (mView == null || mView.mEmulator == null || mView.mTermSession == null) return;
        }
    }

    private void runCommand(int type, byte[] payload) {
        TerminalSession session = mView.mTermSession;
        ByteBuffer data = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN);
        // Anything the user does replaces a cursor movement still going on, except looking around.
        if (type != ChannelNative.CMD_TERM_VIEW && mRouter != null) {
            mRouter.cancel();
            mRouter = null;
        }
        switch (type) {
            case ChannelNative.CMD_TERM_TEXT:
                session.write(new String(payload, StandardCharsets.UTF_8));
                break;
            case ChannelNative.CMD_TERM_KEY:
                if (payload.length >= 8) typeKey(data.getInt(), data.getInt());
                break;
            case ChannelNative.CMD_TERM_VIEW:
                if (payload.length < 12) break;
                long top = data.getLong();
                mViewTop = data.getInt() != 0 ? null : top;
                publish();
                break;
            case ChannelNative.CMD_TERM_ROUTE:
                if (payload.length >= 12) routeCursor(data.getLong(), data.getInt());
                break;
            case ChannelNative.CMD_TERM_PASTE:
                if (payload.length == 0) session.onPasteTextFromClipboard();
                else mView.mEmulator.paste(new String(payload, StandardCharsets.UTF_8));
                break;
            default:
                break;
        }
    }

    /** Goes through the view, so that a key does exactly what it does on a physical keyboard. */
    private void typeKey(int keyCode, int modifiers) {
        int meta = 0;
        if ((modifiers & 1) != 0) meta |= KeyEvent.META_SHIFT_ON | KeyEvent.META_SHIFT_LEFT_ON;
        if ((modifiers & 2) != 0) meta |= KeyEvent.META_CTRL_ON | KeyEvent.META_CTRL_LEFT_ON;
        if ((modifiers & 4) != 0) meta |= KeyEvent.META_ALT_ON | KeyEvent.META_ALT_LEFT_ON;
        long now = SystemClock.uptimeMillis();
        TerminalView view = mView;
        view.onKeyDown(keyCode, new KeyEvent(now, now, KeyEvent.ACTION_DOWN, keyCode, 0, meta,
            KeyCharacterMap.VIRTUAL_KEYBOARD, 0));
        view.onKeyUp(keyCode, new KeyEvent(now, now, KeyEvent.ACTION_UP, keyCode, 0, meta,
            KeyCharacterMap.VIRTUAL_KEYBOARD, 0));
    }

    private void routeCursor(long line, int column) {
        TerminalEmulator emulator = mView.mEmulator;
        long row = line - emulator.getLiveTopLine();
        final TerminalCursorRouter[] router = new TerminalCursorRouter[1];
        final Runnable timeout = () -> {
            if (router[0] == mRouter) router[0].onTimeout();
        };
        router[0] = new TerminalCursorRouter(emulator, mView.mTermSession, row < 0 || row >= emulator.mRows ? -1 : (int) row,
            column, new TerminalCursorRouter.Listener() {
                @Override
                public void schedule(int delayMs) {
                    mHandler.removeCallbacks(timeout);
                    mHandler.postDelayed(timeout, delayMs);
                }

                @Override
                public void onFinished(boolean reached) {
                    mHandler.removeCallbacks(timeout);
                    if (mRouter == router[0]) mRouter = null;
                    if (!reached && mChannel != null) {
                        ChannelNative.pushEvent(mChannel.handle, ChannelNative.REC_TERM_STATUS,
                            ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
                                .putInt(ChannelNative.TERM_STATUS_ROUTE_FAILED).array());
                    }
                }
            });
        mRouter = router[0];
        router[0].start();
    }

}
