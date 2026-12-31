package eu.appsuite.a11y.afc;

import eu.appsuite.a11y.afc.AfcHandle;
import eu.appsuite.a11y.afc.IAccessibilityFastChannelCallback;

/**
 * Accessibility Fast Channel (AFC) handshake — app-agnostic. A screen reader binds this
 * service and calls open() once; everything after flows lock-free through the returned
 * shared-memory region (no per-event Binder traffic). Trust is enforced at runtime by
 * AfcSecurity: a mandatory "caller is an enabled accessibility service" check, plus an
 * optional per-app pre-shared-key challenge (authChallenge / authResponse).
 */
interface IAccessibilityFastChannel {
    /**
     * Optional first step for PSK-protected providers: a fresh random nonce for the reader to
     * sign. Providers without a PSK return an empty array; readers call it anyway so the flow is
     * uniform.
     */
    byte[] authChallenge();

    /**
     * Establish the channel. Returns the region + eventfd descriptors and layout metadata, or
     * null if the caller's ABI version is unsupported. Throws SecurityException if the caller is
     * not an enabled accessibility service, or (when a PSK is configured) the response is wrong.
     *
     * @param clientAbiVersion the reader's supported ABI.
     * @param callback         liveness/poke callback (fallback wakeup + shutdown notice).
     * @param authResponse     HMAC-SHA256(psk, nonce || callerPackageUtf8), or empty if no PSK.
     */
    AfcHandle open(int clientAbiVersion, IAccessibilityFastChannelCallback callback, in byte[] authResponse);

    /** Release the channel for the given epoch (idempotent; stale epochs ignored). */
    void close(long epoch);
}
