package com.the3rdbirthday.recomp

import android.content.Context
import android.opengl.GLSurfaceView
import javax.microedition.khronos.egl.EGL10
import javax.microedition.khronos.egl.EGLConfig
import javax.microedition.khronos.egl.EGLDisplay
import javax.microedition.khronos.opengles.GL10

/**
 * OpenGL ES 3.0 surface view designed for broad GPU compatibility including
 * ARM Mali (MediaTek Dimensity / Helio) without any Adreno/Turnip-only extensions.
 */
class GameSurfaceView(context: Context) : GLSurfaceView(context) {

    init {
        setEGLContextClientVersion(3)
        setEGLConfigChooser(SafeEgl3ConfigChooser())
        preserveEGLContextOnPause = true
        setRenderer(GameRenderer())
        renderMode = RENDERMODE_CONTINUOUSLY
    }

    private class GameRenderer : Renderer {
        override fun onSurfaceCreated(gl: GL10?, config: EGLConfig?) {
            NativeBridge.nativeOnSurfaceCreated()
        }

        override fun onSurfaceChanged(gl: GL10?, width: Int, height: Int) {
            NativeBridge.nativeOnSurfaceChanged(width, height)
        }

        override fun onDrawFrame(gl: GL10?) {
            NativeBridge.nativeOnDrawFrame()
        }
    }

    /**
     * Picks RGBA8888 + Depth24 (preferred) or Depth16 (fallback) with ES 3.0 renderable bit.
     * Avoids requesting multisampling or vendor-specific color/depth formats that fail on some Mali drivers.
     */
    private class SafeEgl3ConfigChooser : EGLConfigChooser {
        override fun chooseConfig(egl: EGL10, display: EGLDisplay): EGLConfig {
            val preferred = intArrayOf(
                EGL10.EGL_RED_SIZE, 8,
                EGL10.EGL_GREEN_SIZE, 8,
                EGL10.EGL_BLUE_SIZE, 8,
                EGL10.EGL_ALPHA_SIZE, 8,
                EGL10.EGL_DEPTH_SIZE, 24,
                EGL10.EGL_STENCIL_SIZE, 8,
                EGL10.EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                EGL10.EGL_NONE
            )
            chooseFirstMatching(egl, display, preferred)?.let { return it }

            val fallbackDepth16 = intArrayOf(
                EGL10.EGL_RED_SIZE, 8,
                EGL10.EGL_GREEN_SIZE, 8,
                EGL10.EGL_BLUE_SIZE, 8,
                EGL10.EGL_ALPHA_SIZE, 0,
                EGL10.EGL_DEPTH_SIZE, 16,
                EGL10.EGL_STENCIL_SIZE, 0,
                EGL10.EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                EGL10.EGL_NONE
            )
            chooseFirstMatching(egl, display, fallbackDepth16)?.let { return it }

            val minimalEs3 = intArrayOf(
                EGL10.EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                EGL10.EGL_NONE
            )
            chooseFirstMatching(egl, display, minimalEs3)?.let { return it }

            throw IllegalStateException("No OpenGL ES 3.0 compatible EGLConfig found on this device.")
        }

        private fun chooseFirstMatching(
            egl: EGL10,
            display: EGLDisplay,
            attribs: IntArray
        ): EGLConfig? {
            val numConfigs = IntArray(1)
            if (!egl.eglChooseConfig(display, attribs, null, 0, numConfigs) || numConfigs[0] <= 0) {
                return null
            }
            val configs = arrayOfNulls<EGLConfig>(numConfigs[0])
            if (!egl.eglChooseConfig(display, attribs, configs, numConfigs[0], numConfigs)) {
                return null
            }
            return configs.firstOrNull { it != null }
        }

        companion object {
            private const val EGL_OPENGL_ES3_BIT = 0x00000040
        }
    }
}
