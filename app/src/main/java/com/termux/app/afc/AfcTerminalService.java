package com.termux.app.afc;

import android.app.Service;
import android.content.Intent;
import android.os.Binder;
import android.os.IBinder;

import androidx.annotation.Nullable;

import eu.appsuite.a11y.afc.AfcAccess;
import eu.appsuite.a11y.afc.AfcHandle;
import eu.appsuite.a11y.afc.IAccessibilityFastChannel;
import eu.appsuite.a11y.afc.IAccessibilityFastChannelCallback;

/**
 * Where a screen reader opens the terminal's Accessibility Fast Channel. Any app can bind this
 * service, but the channel lets one read the terminal and type in it, so it is only given to an
 * accessibility service that the user has enabled: such a service can already do both.
 */
public class AfcTerminalService extends Service {

    private static final int ABI_VERSION = 1;

    private final IAccessibilityFastChannel.Stub mBinder = new IAccessibilityFastChannel.Stub() {
        @Override
        public byte[] authChallenge() {
            return new byte[0]; // No pre-shared key.
        }

        @Override
        public AfcHandle open(int clientAbiVersion, IAccessibilityFastChannelCallback callback, byte[] authResponse) {
            checkCaller();
            if (clientAbiVersion < ABI_VERSION) return null;
            return AfcTerminal.getInstance().open(AfcTerminalService.this);
        }

        @Override
        public void close(long epoch) {
            checkCaller();
            AfcTerminal.getInstance().close(epoch);
        }
    };

    private void checkCaller() {
        if (!AfcAccess.isEnabledAccessibilityService(this, Binder.getCallingUid())) {
            throw new SecurityException("Only an enabled accessibility service can open the terminal's channel");
        }
    }

    @Nullable
    @Override
    public IBinder onBind(Intent intent) {
        return mBinder;
    }

    /** The reader left or died. */
    @Override
    public boolean onUnbind(Intent intent) {
        AfcTerminal.getInstance().close(0);
        return false;
    }

}
