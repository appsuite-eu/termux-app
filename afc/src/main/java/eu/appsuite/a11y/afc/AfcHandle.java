package eu.appsuite.a11y.afc;

import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.Parcelable;

import androidx.annotation.NonNull;

/**
 * What {@link IAccessibilityFastChannel#open} returns to the screen reader: the shared memory region
 * and the two eventfds. The parcel layout is part of the protocol: it must stay the one the reader
 * expects (a Kotlin {@code @Parcelize} class with these fields in this order).
 */
public final class AfcHandle implements Parcelable {

    public final int abiVersion;
    public final long epoch;
    public final long bootId;
    public final int regionBytes;
    public final ParcelFileDescriptor regionFd;
    /** Wakes the reader. */
    public final ParcelFileDescriptor efdA2r;
    /** Wakes the provider. */
    public final ParcelFileDescriptor efdR2a;

    public AfcHandle(int abiVersion, long epoch, long bootId, int regionBytes, ParcelFileDescriptor regionFd,
                     ParcelFileDescriptor efdA2r, ParcelFileDescriptor efdR2a) {
        this.abiVersion = abiVersion;
        this.epoch = epoch;
        this.bootId = bootId;
        this.regionBytes = regionBytes;
        this.regionFd = regionFd;
        this.efdA2r = efdA2r;
        this.efdR2a = efdR2a;
    }

    @Override
    public int describeContents() {
        return CONTENTS_FILE_DESCRIPTOR;
    }

    @Override
    public void writeToParcel(@NonNull Parcel out, int flags) {
        out.writeInt(abiVersion);
        out.writeLong(epoch);
        out.writeLong(bootId);
        out.writeInt(regionBytes);
        out.writeParcelable(regionFd, flags);
        out.writeParcelable(efdA2r, flags);
        out.writeParcelable(efdR2a, flags);
    }

    public static final Creator<AfcHandle> CREATOR = new Creator<AfcHandle>() {
        @Override
        public AfcHandle createFromParcel(Parcel in) {
            ClassLoader loader = AfcHandle.class.getClassLoader();
            return new AfcHandle(in.readInt(), in.readLong(), in.readLong(), in.readInt(),
                in.readParcelable(loader), in.readParcelable(loader), in.readParcelable(loader));
        }

        @Override
        public AfcHandle[] newArray(int size) {
            return new AfcHandle[size];
        }
    };

}
