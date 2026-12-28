# SPDX-License-Identifier: GPL-3.0-or-later
# R8 / ProGuard keep rules for third-party Android hosts integrating Selenis
# (libselenis_android.so JNI entrypoints and native-to-Java callbacks).

-keep class com.tyranor.runtime.selenis.SelenisPlayerActivity {
    native <methods>;
    void onNativeExitRequested();
    void presentDialog(long, byte[], byte[], boolean, boolean, int);
    int routeDirectNativeSericaPath(byte[]);
}

-keep class com.tyranor.runtime.selenis.FullscreenMovie {
    native <methods>;
    public static void update(android.app.Activity, long, int, boolean, boolean);
    public static void control(android.app.Activity, long, int, int, int, long);
}
