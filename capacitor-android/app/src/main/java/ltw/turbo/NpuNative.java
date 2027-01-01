package ltw.turbo;

final class NpuNative {
    private static final boolean AVAILABLE;

    static {
        boolean ok = false;
        try {
            System.loadLibrary("npuprobe");
            ok = true;
        } catch (Throwable ignored) {
        }
        AVAILABLE = ok;
    }

    private NpuNative() {
    }

    static boolean isAvailable() {
        return AVAILABLE;
    }

    static native String queryNnapi();
}
