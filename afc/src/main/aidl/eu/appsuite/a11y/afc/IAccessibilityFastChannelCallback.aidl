package eu.appsuite.a11y.afc;

/**
 * Reader-side callback. The data path is shared memory + eventfd; this exists only for
 * (a) a fallback wakeup if eventfd handover misbehaves on some OEM, and (b) telling the
 * reader the writer is going away so it can tear down promptly instead of timing out.
 */
interface IAccessibilityFastChannelCallback {
    /** Fallback "data is available" poke (one cheap oneway call per batch, not per record). */
    oneway void poke();

    /** The writer is shutting the channel down; stop reading and unmap. */
    oneway void onWriterShuttingDown();
}
