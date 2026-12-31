package eu.appsuite.a11y.afc;

/**
 * JNI binding of the shared memory channel (afc_channel.cpp), which registers every method below by
 * name. Handles are native pointers. The provider (this app) uses the writer methods; the reader ones
 * are only there because the native library is the one the screen reader uses too.
 */
public final class ChannelNative {

    /** Commands sent by the reader, see AFC_REC_CMD_* in afc_chan_abi.h. */
    public static final int CMD_TERM_TEXT = 1010;
    public static final int CMD_TERM_KEY = 1011;
    public static final int CMD_TERM_VIEW = 1012;
    public static final int CMD_TERM_ROUTE = 1013;
    public static final int CMD_TERM_PASTE = 1014;

    /** Records sent to the reader. */
    public static final int REC_TERM_STATUS = 7;
    public static final int TERM_STATUS_ROUTE_FAILED = 1;

    static {
        System.loadLibrary("afcchan");
    }

    private ChannelNative() {
    }

    // Writer (the provider).
    public static native long createWriter(int a2rCap, int r2aCap, int focusCap, int maxRecord, long bootId);
    public static native long createTerminalWriter(int a2rCap, int r2aCap, int maxRecord, int screenCells, long bootId);
    /** @param record 16 ints of metadata as laid out in afc_screen_block, then 2 ints per cell. */
    public static native boolean publishScreen(long handle, int[] record, int length);
    public static native int regionFd(long handle);
    public static native int efdA2r(long handle);
    public static native int efdR2a(long handle);
    public static native int regionBytes(long handle);
    public static native void publishFocus(long handle, long nodeId, long monoSeq, byte[] nodeRecord);
    public static native boolean pushEvent(long handle, int type, byte[] record);
    /** Commands from the reader, framed as {u16 type, u16 flags, u32 length, payload}, or null after blockMs. */
    public static native byte[] pollCommands(long handle, int blockMs);
    public static native void setWriterAlive(long handle, boolean alive);
    public static native void setScreenCovered(long handle, boolean covered);
    public static native void setEpoch(long handle, long epoch);
    public static native void destroyWriter(long handle);

    // Reader.
    public static native long openReader(int regionFd, int efdA2r, int efdR2a, int regionBytes);
    public static native byte[] readFocus(long handle);
    public static native int[] readScreen(long handle, long lastSequence);
    public static native int readerHeaderFlags(long handle);
    public static native byte[] pollEvents(long handle, int blockMs);
    public static native boolean sendCommand(long handle, int type, byte[] payload);
    public static native void closeReader(long handle);

}
