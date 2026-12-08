package com.wowee.client;

/**
 * The thin-client switch.
 *
 * A build that has a bridge URL baked in does not install the game's data on
 * the device. It keeps a small sparse tree, asks the bridge for one asset at a
 * time as the client opens it, and ends up with the same in-game interface
 * because the files it reads are the same files - they simply arrive over the
 * network the first time instead of being copied in beforehand.
 *
 * This is deliberately separate from DATA_BASE_URL, which belongs to the pack
 * installer in SetupActivity: that one publishes version.json and zips, and
 * pointing it at a bridge would only make it look for a manifest that is not
 * there.
 *
 * Resolution order, lowest to highest:
 *   1. BuildConfig.BRIDGE_URL      baked in at build time
 *   2. debug.wowee.bridge          a system property, so a build can be aimed
 *                                  at another host without a rebuild
 */
final class StreamingMode {

    private StreamingMode() {
    }

    /** The bridge this build talks to, or null when it installs data instead. */
    static String bridgeUrl() {
        String override = DataClient.systemProperty("debug.wowee.bridge");
        String base = override != null && !override.trim().isEmpty()
                ? override.trim() : BuildConfig.BRIDGE_URL;
        if (base == null) {
            return null;
        }
        base = base.trim();
        if (base.isEmpty() || base.contains("SEU-SERVIDOR-AQUI")) {
            return null;
        }
        if (!base.startsWith("http://") && !base.startsWith("https://")) {
            return null;
        }
        while (base.endsWith("/")) {
            base = base.substring(0, base.length() - 1);
        }
        return base;
    }

    static boolean enabled() {
        return bridgeUrl() != null;
    }

    /**
     * The bearer token, when the bridge was started with one. Empty is a valid
     * answer: a bridge on a LAN with nobody else on it needs no token.
     */
    static String token() {
        String override = DataClient.systemProperty("debug.wowee.bridgetoken");
        String value = override != null && !override.trim().isEmpty()
                ? override.trim() : BuildConfig.BRIDGE_TOKEN;
        return value == null ? "" : value.trim();
    }

    /** How many assets may be in flight at once. Phones are not desktops. */
    static String concurrency() {
        return "4";
    }
}
