package eu.appsuite.a11y.afc;

import android.content.ComponentName;
import android.content.Context;
import android.provider.Settings;

/** Who may open the channel: only an accessibility service the user has enabled in the settings. */
public final class AfcAccess {

    private AfcAccess() {
    }

    /** Whether one of the packages running as {@code uid} has an enabled accessibility service. */
    public static boolean isEnabledAccessibilityService(Context context, int uid) {
        String[] packages = context.getPackageManager().getPackagesForUid(uid);
        String enabled = Settings.Secure.getString(context.getContentResolver(),
            Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES);
        return isListed(packages, enabled);
    }

    static boolean isListed(String[] packages, String enabledServices) {
        if (packages == null || enabledServices == null) return false;
        for (String entry : enabledServices.split(":")) {
            ComponentName component = ComponentName.unflattenFromString(entry);
            if (component == null) continue;
            for (String name : packages) {
                if (component.getPackageName().equals(name)) return true;
            }
        }
        return false;
    }

}
