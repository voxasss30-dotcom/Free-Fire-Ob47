package com.the3rdbirthday.recomp

import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.provider.OpenableColumns
import android.view.View
import android.view.WindowManager
import android.widget.Button
import android.widget.FrameLayout
import android.widget.RadioGroup
import android.widget.SeekBar
import android.widget.Switch
import android.widget.TextView
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import kotlin.math.roundToInt

class MainActivity : AppCompatActivity() {

    private lateinit var appSettings: AppSettings
    private var settings = AppSettingsData()

    private lateinit var pickerScreen: View
    private lateinit var gameContainer: View
    private lateinit var surfaceHolder: FrameLayout
    private lateinit var virtualControls: VirtualControlsOverlay
    private lateinit var editLayoutBar: View
    private lateinit var settingsOverlay: View

    private lateinit var tvIsoStatus: TextView
    private lateinit var tvHudStatus: TextView
    private lateinit var tvFpsBadge: TextView
    private lateinit var btnPickIso: Button
    private lateinit var btnOpenSettings: Button
    private lateinit var btnLaunchGame: Button
    private lateinit var btnToggleHud: Button
    private lateinit var btnOpenMenu: Button

    // Settings widgets
    private lateinit var rgResScale: RadioGroup
    private lateinit var rgFpsLimit: RadioGroup
    private lateinit var swShowFps: Switch
    private lateinit var tvCtrlScaleLabel: TextView
    private lateinit var sbCtrlScale: SeekBar
    private lateinit var tvCtrlOpacityLabel: TextView
    private lateinit var sbCtrlOpacity: SeekBar
    private lateinit var swHaptic: Switch
    private lateinit var swAudio: Switch
    private lateinit var tvSavePath: TextView
    private lateinit var tvBootDiagnostics: TextView

    private var gameSurfaceView: GameSurfaceView? = null
    private var isoReady = false
    private var gameStarted = false
    private var isUpdatingSettingsUi = false

    private val fpsHandler = Handler(Looper.getMainLooper())
    private val fpsRunnable = object : Runnable {
        override fun run() {
            try {
                if (gameContainer.visibility == View.VISIBLE) {
                    if (settings.showFps) {
                        val fps = NativeBridge.nativeGetCurrentFps()
                        tvFpsBadge.visibility = View.VISIBLE
                        tvFpsBadge.text = "${fps.roundToInt()} FPS"
                    } else {
                        tvFpsBadge.visibility = View.GONE
                    }
                    tvHudStatus.text = NativeBridge.nativeGetStatus()
                } else {
                    tvFpsBadge.visibility = View.GONE
                }
                if (settingsOverlay.visibility == View.VISIBLE) {
                    tvBootDiagnostics.text = NativeBridge.nativeGetDiagnostics()
                }
            } catch (_: Throwable) {
            }
            if (!isFinishing && !isDestroyed) {
                fpsHandler.postDelayed(this, 500L)
            }
        }
    }

    private val openIsoLauncher = registerForActivityResult(
        ActivityResultContracts.OpenDocument()
    ) { uri: Uri? ->
        if (uri != null) {
            try {
                contentResolver.takePersistableUriPermission(
                    uri,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION
                )
            } catch (_: Throwable) {
            }
            saveLastIsoUri(uri)
            attachIsoFromUri(uri, fromAutoRestore = false)
        }
    }

    private val openSaveDirLauncher = registerForActivityResult(
        ActivityResultContracts.OpenDocumentTree()
    ) { uri: Uri? ->
        if (uri != null) {
            try {
                contentResolver.takePersistableUriPermission(
                    uri,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                )
            } catch (_: Throwable) {
            }
            settings = settings.copy(saveDataUri = uri.toString())
            appSettings.save(settings)
            tvSavePath.text = uri.toString()
            // Note: POSIX HLE fallback stays in app-private dir; SAF URI is persisted for future SAF sync
            NativeBridge.nativeSetSaveDataPath(getDefaultSaveRoot())
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setContentView(R.layout.activity_main)
        enableImmersiveFullscreen()

        appSettings = AppSettings(this)
        settings = appSettings.load()

        bindViews()
        NativeBridge.nativeInit(filesDir.absolutePath)
        NativeBridge.nativeSetAssetManager(assets)
        NativeBridge.nativeSetSaveDataPath(getDefaultSaveRoot())

        // Restore custom virtual button positions & visual settings
        virtualControls.loadCustomPositions(appSettings.loadControlPositions())
        virtualControls.onLayoutChanged = { positions ->
            appSettings.saveControlPositions(positions)
        }
        applySettingsToRuntime()
        populateSettingsUi()
        wireSettingsListeners()

        btnPickIso.setOnClickListener {
            openIsoLauncher.launch(arrayOf("*/*"))
        }

        btnOpenSettings.setOnClickListener {
            openSettingsOverlay()
        }

        btnOpenMenu.setOnClickListener {
            openSettingsOverlay()
        }

        btnLaunchGame.setOnClickListener {
            if (isoReady) {
                launchGameSurface()
            }
        }

        btnToggleHud.setOnClickListener {
            virtualControls.visibility =
                if (virtualControls.visibility == View.VISIBLE) View.GONE else View.VISIBLE
        }

        loadLastIsoUri()?.let { uri ->
            attachIsoFromUri(uri, fromAutoRestore = true)
        }
    }

    private fun bindViews() {
        pickerScreen = findViewById(R.id.picker_screen)
        gameContainer = findViewById(R.id.game_container)
        surfaceHolder = findViewById(R.id.surface_holder)
        virtualControls = findViewById(R.id.virtual_controls)
        editLayoutBar = findViewById(R.id.edit_layout_bar)
        settingsOverlay = findViewById(R.id.settings_overlay)

        tvIsoStatus = findViewById(R.id.tv_iso_status)
        tvHudStatus = findViewById(R.id.tv_hud_status)
        tvFpsBadge = findViewById(R.id.tv_fps_badge)
        btnPickIso = findViewById(R.id.btn_pick_iso)
        btnOpenSettings = findViewById(R.id.btn_open_settings)
        btnLaunchGame = findViewById(R.id.btn_launch_game)
        btnToggleHud = findViewById(R.id.btn_toggle_hud)
        btnOpenMenu = findViewById(R.id.btn_open_menu)

        rgResScale = findViewById(R.id.rg_res_scale)
        rgFpsLimit = findViewById(R.id.rg_fps_limit)
        swShowFps = findViewById(R.id.sw_show_fps)
        tvCtrlScaleLabel = findViewById(R.id.tv_ctrl_scale_label)
        sbCtrlScale = findViewById(R.id.sb_ctrl_scale)
        tvCtrlOpacityLabel = findViewById(R.id.tv_ctrl_opacity_label)
        sbCtrlOpacity = findViewById(R.id.sb_ctrl_opacity)
        swHaptic = findViewById(R.id.sw_haptic)
        swAudio = findViewById(R.id.sw_audio)
        tvSavePath = findViewById(R.id.tv_save_path)
        tvBootDiagnostics = findViewById(R.id.tv_boot_diagnostics)
    }

    private fun populateSettingsUi() {
        isUpdatingSettingsUi = true
        try {
            when (settings.resolutionScale) {
                2 -> rgResScale.check(R.id.rb_scale_2x)
                3 -> rgResScale.check(R.id.rb_scale_3x)
                else -> rgResScale.check(R.id.rb_scale_1x)
            }
            rgFpsLimit.check(if (settings.frameLimitFps == 30) R.id.rb_fps_30 else R.id.rb_fps_60)
            swShowFps.isChecked = settings.showFps

            val scaleProgress = ((settings.controlScale - 0.6f) * 100f).roundToInt().coerceIn(0, 90)
            sbCtrlScale.progress = scaleProgress
            tvCtrlScaleLabel.text = "Ukuran: ${(settings.controlScale * 100f).roundToInt()}%"

            val opacityProgress = ((settings.controlOpacity - 0.15f) * 100f).roundToInt().coerceIn(0, 85)
            sbCtrlOpacity.progress = opacityProgress
            tvCtrlOpacityLabel.text = "Transparansi: ${(settings.controlOpacity * 100f).roundToInt()}%"

            swHaptic.isChecked = settings.hapticFeedback
            swAudio.isChecked = settings.audioEnabled
            tvSavePath.text = if (settings.saveDataUri.isNotEmpty()) settings.saveDataUri else getDefaultSaveRoot()
        } finally {
            isUpdatingSettingsUi = false
        }
    }

    private fun wireSettingsListeners() {
        findViewById<Button>(R.id.btn_close_settings).setOnClickListener {
            closeSettingsOverlay()
        }

        rgResScale.setOnCheckedChangeListener { _, checkedId ->
            if (isUpdatingSettingsUi) return@setOnCheckedChangeListener
            val scale = when (checkedId) {
                R.id.rb_scale_2x -> 2
                R.id.rb_scale_3x -> 3
                else -> 1
            }
            settings = settings.copy(resolutionScale = scale)
            persistAndApplySettings()
        }

        rgFpsLimit.setOnCheckedChangeListener { _, checkedId ->
            if (isUpdatingSettingsUi) return@setOnCheckedChangeListener
            val fps = if (checkedId == R.id.rb_fps_30) 30 else 60
            settings = settings.copy(frameLimitFps = fps)
            persistAndApplySettings()
        }

        swShowFps.setOnCheckedChangeListener { _, isChecked ->
            if (isUpdatingSettingsUi) return@setOnCheckedChangeListener
            settings = settings.copy(showFps = isChecked)
            persistAndApplySettings()
        }

        sbCtrlScale.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                val scale = 0.6f + (progress / 100f)
                tvCtrlScaleLabel.text = "Ukuran: ${(scale * 100f).roundToInt()}%"
                if (fromUser && !isUpdatingSettingsUi) {
                    settings = settings.copy(controlScale = scale)
                    persistAndApplySettings()
                }
            }
            override fun onStartTrackingTouch(seekBar: SeekBar?) {}
            override fun onStopTrackingTouch(seekBar: SeekBar?) {}
        })

        sbCtrlOpacity.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                val opacity = 0.15f + (progress / 100f)
                tvCtrlOpacityLabel.text = "Transparansi: ${(opacity * 100f).roundToInt()}%"
                if (fromUser && !isUpdatingSettingsUi) {
                    settings = settings.copy(controlOpacity = opacity)
                    persistAndApplySettings()
                }
            }
            override fun onStartTrackingTouch(seekBar: SeekBar?) {}
            override fun onStopTrackingTouch(seekBar: SeekBar?) {}
        })

        swHaptic.setOnCheckedChangeListener { _, isChecked ->
            if (isUpdatingSettingsUi) return@setOnCheckedChangeListener
            settings = settings.copy(hapticFeedback = isChecked)
            persistAndApplySettings()
        }

        swAudio.setOnCheckedChangeListener { _, isChecked ->
            if (isUpdatingSettingsUi) return@setOnCheckedChangeListener
            settings = settings.copy(audioEnabled = isChecked)
            persistAndApplySettings()
        }

        findViewById<Button>(R.id.btn_edit_ctrl_pos).setOnClickListener {
            enterEditLayoutMode()
        }

        findViewById<Button>(R.id.btn_reset_ctrl_pos).setOnClickListener {
            resetControlLayout()
        }

        findViewById<Button>(R.id.btn_reset_layout_inline).setOnClickListener {
            resetControlLayout()
        }

        findViewById<Button>(R.id.btn_save_layout_inline).setOnClickListener {
            exitEditLayoutMode()
        }

        findViewById<Button>(R.id.btn_pick_save_dir).setOnClickListener {
            openSaveDirLauncher.launch(null)
        }
    }

    private fun persistAndApplySettings() {
        appSettings.save(settings)
        applySettingsToRuntime()
    }

    private fun applySettingsToRuntime() {
        virtualControls.applySettings(
            scale = settings.controlScale,
            opacity = settings.controlOpacity,
            haptic = settings.hapticFeedback
        )
        NativeBridge.nativeUpdateSettings(
            resolutionScale = settings.resolutionScale,
            frameLimitFps = settings.frameLimitFps,
            audioEnabled = settings.audioEnabled
        )
        tvFpsBadge.visibility = if (settings.showFps && gameContainer.visibility == View.VISIBLE) {
            View.VISIBLE
        } else {
            View.GONE
        }
    }

    private fun openSettingsOverlay() {
        populateSettingsUi()
        tvBootDiagnostics.text = try {
            NativeBridge.nativeGetDiagnostics()
        } catch (_: Throwable) {
            "Diagnostik belum tersedia"
        }
        settingsOverlay.visibility = View.VISIBLE
        NativeBridge.nativePause()
    }

    private fun closeSettingsOverlay() {
        settingsOverlay.visibility = View.GONE
        if (!virtualControls.editLayoutMode) {
            NativeBridge.nativeResume()
        }
        enableImmersiveFullscreen()
    }

    private fun enterEditLayoutMode() {
        settingsOverlay.visibility = View.GONE
        pickerScreen.visibility = View.GONE
        gameContainer.visibility = View.VISIBLE
        virtualControls.visibility = View.VISIBLE
        virtualControls.editLayoutMode = true
        editLayoutBar.visibility = View.VISIBLE
        NativeBridge.nativePause()
    }

    private fun exitEditLayoutMode() {
        appSettings.saveControlPositions(virtualControls.getPositionsSnapshot())
        virtualControls.editLayoutMode = false
        editLayoutBar.visibility = View.GONE
        if (!gameStarted) {
            gameContainer.visibility = View.GONE
            pickerScreen.visibility = View.VISIBLE
        } else {
            NativeBridge.nativeResume()
        }
        enableImmersiveFullscreen()
    }

    private fun resetControlLayout() {
        appSettings.clearControlPositions()
        virtualControls.resetDefaultPositions()
    }

    private fun getDefaultSaveRoot(): String = "${filesDir.absolutePath}/ms0"

    private fun attachIsoFromUri(uri: Uri, fromAutoRestore: Boolean) {
        try {
            val displayName = queryDisplayName(uri) ?: uri.lastPathSegment ?: "game.iso"
            val pfd = contentResolver.openFileDescriptor(uri, "r")
            if (pfd == null) {
                if (fromAutoRestore) clearLastIsoUri()
                tvIsoStatus.text = "File descriptor kosong untuk: $displayName"
                setLaunchEnabled(false)
                return
            }

            val detachedFd = pfd.detachFd()
            val ok = NativeBridge.nativeSetIsoFd(detachedFd, displayName)
            isoReady = ok
            if (!ok && fromAutoRestore) {
                clearLastIsoUri()
            }
            tvIsoStatus.text = NativeBridge.nativeGetIsoSummary()
            setLaunchEnabled(ok)
        } catch (t: Throwable) {
            if (fromAutoRestore) clearLastIsoUri()
            tvIsoStatus.text = "Gagal membuka file ISO: ${t.message ?: t.javaClass.simpleName}"
            setLaunchEnabled(false)
        }
    }

    private fun setLaunchEnabled(enabled: Boolean) {
        btnLaunchGame.isEnabled = enabled
        btnLaunchGame.alpha = if (enabled) 1.0f else 0.5f
    }

    private fun launchGameSurface() {
        pickerScreen.visibility = View.GONE
        settingsOverlay.visibility = View.GONE
        gameContainer.visibility = View.VISIBLE
        enableImmersiveFullscreen()

        if (gameSurfaceView == null) {
            val glView = GameSurfaceView(this)
            gameSurfaceView = glView
            surfaceHolder.addView(
                glView,
                FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.MATCH_PARENT
                )
            )
        }

        if (!gameStarted) {
            gameStarted = NativeBridge.nativeStartGame()
        }
        applySettingsToRuntime()
        tvHudStatus.text = NativeBridge.nativeGetStatus()
        fpsHandler.removeCallbacks(fpsRunnable)
        fpsHandler.post(fpsRunnable)
    }

    private fun queryDisplayName(uri: Uri): String? {
        return try {
            contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)
                ?.use { cursor ->
                    if (cursor.moveToFirst()) cursor.getString(0) else null
                }
        } catch (_: Throwable) {
            null
        }
    }

    private fun saveLastIsoUri(uri: Uri) {
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
            .edit()
            .putString(KEY_LAST_ISO_URI, uri.toString())
            .apply()
    }

    private fun clearLastIsoUri() {
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
            .edit()
            .remove(KEY_LAST_ISO_URI)
            .apply()
    }

    private fun loadLastIsoUri(): Uri? {
        val raw = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
            .getString(KEY_LAST_ISO_URI, null) ?: return null
        return try {
            Uri.parse(raw)
        } catch (_: Throwable) {
            null
        }
    }

    private fun enableImmersiveFullscreen() {
        WindowCompat.setDecorFitsSystemWindows(window, false)
        val controller = WindowCompat.getInsetsController(window, window.decorView)
        controller.systemBarsBehavior =
            WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        controller.hide(WindowInsetsCompat.Type.systemBars())
    }

    override fun onResume() {
        super.onResume()
        enableImmersiveFullscreen()
        gameSurfaceView?.onResume()
        if (settingsOverlay.visibility != View.VISIBLE && !virtualControls.editLayoutMode) {
            NativeBridge.nativeResume()
        }
        fpsHandler.removeCallbacks(fpsRunnable)
        fpsHandler.post(fpsRunnable)
    }

    override fun onPause() {
        super.onPause()
        fpsHandler.removeCallbacks(fpsRunnable)
        NativeBridge.nativePause()
        gameSurfaceView?.onPause()
    }

    override fun onDestroy() {
        super.onDestroy()
        fpsHandler.removeCallbacks(fpsRunnable)
        NativeBridge.nativeDestroy()
    }

    companion object {
        private const val PREFS_NAME = "t3b_recomp_prefs"
        private const val KEY_LAST_ISO_URI = "last_iso_uri"
    }
}
