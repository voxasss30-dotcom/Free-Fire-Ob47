package com.the3rdbirthday.recomp

import android.content.res.AssetManager

object NativeBridge {
    init {
        System.loadLibrary("3rdbirthday")
    }

    external fun nativeInit(appFilesDir: String)
    external fun nativeSetAssetManager(assetManager: AssetManager)
    external fun nativeSetIsoFd(fd: Int, displayName: String): Boolean
    external fun nativeGetIsoSummary(): String
    external fun nativeStartGame(): Boolean
    external fun nativeOnSurfaceCreated()
    external fun nativeOnSurfaceChanged(width: Int, height: Int)
    external fun nativeOnDrawFrame()
    external fun nativeUpdateControls(buttonsMask: Int, lx: Int, ly: Int)
    external fun nativeUpdateSettings(resolutionScale: Int, frameLimitFps: Int, audioEnabled: Boolean)
    external fun nativeSetSaveDataPath(path: String)
    external fun nativeGetCurrentFps(): Float
    external fun nativePause()
    external fun nativeResume()
    external fun nativeDestroy()
    external fun nativeGetStatus(): String
    external fun nativeGetDiagnostics(): String
}
