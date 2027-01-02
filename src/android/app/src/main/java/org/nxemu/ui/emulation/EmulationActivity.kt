package org.nxemu.ui.emulation

import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.content.res.Configuration
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.ImageDecoder
import android.graphics.PixelFormat
import android.graphics.drawable.AnimatedImageDrawable
import android.graphics.drawable.BitmapDrawable
import android.graphics.drawable.Drawable
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Base64
import android.util.Log
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowManager
import android.widget.ImageView
import android.widget.TextView
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.core.view.WindowCompat
import androidx.drawerlayout.widget.DrawerLayout
import org.nxemu.NXCoreSetting
import org.nxemu.NXUISetting
import org.nxemu.NativeLibrary
import org.nxemu.R
import org.nxemu.features.input.NativeInput
import org.nxemu.overlay.InputOverlay
import org.nxemu.overlay.model.OverlayLayout
import org.nxemu.ui.main.NativeUi
import org.nxemu.ui.main.SettingsActivity
import org.nxemu.ui.main.UiSurface
import org.nxemu.utils.InputHandler
import org.nxemu.utils.NativeConfig
import org.nxemu.utils.ThemeHelper
import org.nxemu.utils.Translation.tr
import org.nxemu.utils.Translation.trCount
import org.json.JSONObject
import java.nio.ByteBuffer
import java.text.DateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

class EmulationActivity : ComponentActivity(), SurfaceHolder.Callback, SensorEventListener {
    private val executor = nativeExecutor
    private val nativeSurfaceSessionOpen = AtomicBoolean(false)
    private val sessionToken = Any()
    // The game this activity's native session runs; read and written on the native executor only.
    private var runningPath: String? = null
    private var runningProgramId = 0L
    private var defaultLoadingImage: Drawable? = null
    private var explicitExit = false
    private var leavingApp = false
    private lateinit var pausedFrameImage: ImageView
    private val captureInFlight = AtomicBoolean(false)
    private val pausedFrameListener = { updatePauseLabel() }
    private val perfStatsHandler = Handler(Looper.getMainLooper())
    private var perfStatsUpdater: Runnable? = null
    private lateinit var loadingIndicator: View
    private lateinit var loadingCornerLogo: ImageView
    private lateinit var loadingCornerBanner: ImageView
    private lateinit var loadingImage: ImageView
    private lateinit var loadingTitle: TextView
    private lateinit var showFpsText: TextView
    private lateinit var showDeviceText: TextView
    private lateinit var surfaceInputOverlay: InputOverlay
    private lateinit var appletSurface: SurfaceView
    private var appletsShown = false
    private val motionGyro = FloatArray(3)
    private val motionAccel = FloatArray(3)
    private var motionTimestamp = 0L
    private lateinit var drawerLayout: DrawerLayout
    private lateinit var pauseItem: TextView
    private lateinit var pausedIcon: ImageView
    private lateinit var lockDrawerItem: TextView
    private lateinit var overlayAppVersion: String
    private lateinit var overlayPhoneModel: String
    private lateinit var overlaySoc: String
    private var drawerStickY = 0
    private val drawerStickRepeat = object : Runnable {
        override fun run() {
            if (drawerStickY == 0 || !::drawerLayout.isInitialized || !drawerLayout.isDrawerOpen(Gravity.START)) {
                return
            }
            moveDrawerFocus(drawerStickY)
            perfStatsHandler.postDelayed(this, DRAWER_REPEAT_MS)
        }
    }

    // Only the activity that owns the native session reacts to its program events.
    private val programEventListener: () -> Unit = {
        executor.execute {
            if (sessionOwner !== sessionToken) {
                return@execute
            }
            when (NativeLibrary.processProgramEvents()) {
                NativeLibrary.PROGRAM_EVENT_RELOADED -> runOnUiThread { showLoading() }
                NativeLibrary.PROGRAM_EVENT_EXITED -> runOnUiThread { exitGame() }
                NativeLibrary.PROGRAM_EVENT_FAILED -> runOnUiThread {
                    Toast.makeText(this, tr("Could not start the next part of this game."), Toast.LENGTH_LONG).show()
                    exitGame()
                }
            }
        }
    }

    private val appletsShownListener: (Boolean) -> Unit = { shown ->
        runOnUiThread { showApplets(shown) }
    }

    private val settingChangedListener: (String) -> Unit = { setting ->
        if (setting == NXCoreSetting.DisplayedFrames) {
            runOnUiThread { hideLoadingIfFirstFrame() }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setContentView(R.layout.activity_emulation)

        WindowCompat.setDecorFitsSystemWindows(window, false)
        ThemeHelper.hideSystemBars(this)

        loadingIndicator = findViewById(R.id.loading_indicator)
        loadingCornerLogo = findViewById(R.id.loading_corner_logo)
        loadingCornerBanner = findViewById(R.id.loading_corner_banner)
        loadingImage = findViewById(R.id.loading_image)
        defaultLoadingImage = loadingImage.drawable
        loadingTitle = findViewById(R.id.loading_title)
        loadingTitle.text = getString(R.string.app_name)
        findViewById<TextView>(R.id.loading_text).text = tr("Loading...")
        showFpsText = findViewById(R.id.show_fps_text)
        showDeviceText = findViewById(R.id.show_device_text)
        surfaceInputOverlay = findViewById(R.id.surface_input_overlay)
        surfaceInputOverlay.setZOrderMediaOverlay(true)
        surfaceInputOverlay.holder.setFormat(PixelFormat.TRANSLUCENT)
        appletSurface = findViewById(R.id.applet_surface)
        appletSurface.setZOrderMediaOverlay(true)
        appletSurface.holder.setFormat(PixelFormat.TRANSLUCENT)
        drawerLayout = findViewById(R.id.drawer_layout)
        pauseItem = findViewById(R.id.menu_pause)
        pausedIcon = findViewById(R.id.paused_icon)
        pausedFrameImage = findViewById(R.id.paused_frame_image)
        frameListener = pausedFrameListener
        pausedIcon.setOnClickListener {
            if (NativeLibrary.isPaused()) {
                resumeAfterBackground.set(false)
                NativeLibrary.unpauseEmulation()
                clearPausedFrame()
                updatePauseLabel()
            }
        }
        lockDrawerItem = findViewById(R.id.menu_lock_drawer)
        setupInGameDrawer()
        updateInputOverlayLayout()
        cacheDeviceOverlayInfo()

        NativeLibrary.addSettingChangedListener(settingChangedListener)
        NativeLibrary.addProgramEventListener(programEventListener)
        NativeLibrary.addAppletsShownListener(appletsShownListener)
        NativeUi.start(applicationContext.assets)
        UiSurface(appletSurface, NativeUi.openApplets(ThemeHelper.isDark(this)), everyFingerTaps = true)
        hideLoadingIfFirstFrame()

        onBackPressedDispatcher.addCallback(
            this,
            object : OnBackPressedCallback(true) {
                override fun handleOnBackPressed() {
                    if (drawerLayout.isDrawerOpen(Gravity.START)) {
                        drawerLayout.closeDrawer(Gravity.START)
                    } else {
                        drawerLayout.openDrawer(Gravity.START)
                    }
                }
            },
        )

        val path = intent.getStringExtra(EXTRA_GAME_PATH)
        if (path.isNullOrEmpty()) {
            Log.e(TAG, "Missing EXTRA_GAME_PATH")
            finish()
            return
        }
        val programId = intent.getLongExtra(EXTRA_PROGRAM_ID, 0L)
        executor.execute { loadRomInfo(path, programId) }

        findViewById<SurfaceView>(R.id.emulation_surface).holder.addCallback(this)
    }

    // MainActivity sends a game here with REORDER_TO_FRONT: the same game resumes, another one replaces it in place.
    // Starting a game unloads the running one, so a replacement that can't be opened is refused and the game stays.
    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        val path = intent.getStringExtra(EXTRA_GAME_PATH)
        val programId = intent.getLongExtra(EXTRA_PROGRAM_ID, 0L)
        val currentPath = this.intent.getStringExtra(EXTRA_GAME_PATH)
        val currentProgramId = this.intent.getLongExtra(EXTRA_PROGRAM_ID, 0L)
        if (path.isNullOrEmpty() || isFinishing || (path == currentPath && (programId == 0L || programId == currentProgramId))) {
            return
        }
        executor.execute {
            val replacesGame = ownsSession()
            if (replacesGame && !NativeLibrary.canOpenRom(path, programId)) {
                Log.w(TAG, "Refused replacement game: $path")
                runOnUiThread {
                    Toast.makeText(this, tr("This game can't be opened."), Toast.LENGTH_LONG).show()
                }
                return@execute
            }
            runOnUiThread { switchGame(intent, path, programId) }
        }
    }

    private fun switchGame(intent: Intent, path: String, programId: Long) {
        if (isFinishing || isDestroyed) {
            return
        }
        setIntent(intent)
        clearPausedFrame()
        stopPerfOverlay()
        loadingTitle.text = getString(R.string.app_name)
        loadingImage.setImageDrawable(defaultLoadingImage)
        loadingIndicator.visibility = View.VISIBLE
        updateInputOverlayVisibility()
        executor.execute { loadRomInfo(path, programId) }
        val surface = findViewById<SurfaceView>(R.id.emulation_surface).holder.surface
        if (surface != null && surface.isValid) {
            attachSurface(surface)
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            ThemeHelper.hideSystemBars(this)
        }
    }

    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        // Android kills the emulator first under memory pressure: hand GPU memory and freed native heap back.
        NativeLibrary.trimMemory(level)
    }

    override fun onUserLeaveHint() {
        leavingApp = true
        super.onUserLeaveHint()
    }

    override fun onResume() {
        super.onResume()
        leavingApp = false
        val surface = findViewById<SurfaceView>(R.id.emulation_surface).holder.surface
        if (surface != null && surface.isValid) {
            unpauseIfBackgrounded()
        }
        updatePauseLabel()
        if (NativeLibrary.isPaused() && pausedFrame == null) {
            capturePausedFrame()
        }
        InputHandler.updateControllerData()
        if (::surfaceInputOverlay.isInitialized) {
            updateInputOverlayLayout()
            surfaceInputOverlay.refreshControls()
        }
        startMotionSensors()
    }

    override fun onPause() {
        stopMotionSensors()
        releaseDrawerStick()
        val leftApp = leavingApp
        if (!NativeLibrary.isPaused()) {
            NativeLibrary.pauseEmulation()
            resumeAfterBackground.set(true)
        }
        if (leftApp) {
            capturePausedFrame()
        }
        leavingApp = false
        super.onPause()
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (event.keyCode == KeyEvent.KEYCODE_BACK) {
            return super.dispatchKeyEvent(event)
        }
        val source = event.source
        val fromGamepad = source and InputDevice.SOURCE_GAMEPAD == InputDevice.SOURCE_GAMEPAD ||
            source and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK
        if (!fromGamepad) {
            return super.dispatchKeyEvent(event)
        }
        if (::drawerLayout.isInitialized && drawerLayout.isDrawerOpen(Gravity.START)) {
            handleDrawerPad(event)
            return true
        }
        if (InputHandler.dispatchKeyEvent(event)) {
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
        val fromStick = event.source and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK ||
            event.source and InputDevice.SOURCE_GAMEPAD == InputDevice.SOURCE_GAMEPAD
        if (fromStick && ::drawerLayout.isInitialized && drawerLayout.isDrawerOpen(Gravity.START)) {
            handleDrawerStick(event)
            return true
        }
        if (InputHandler.dispatchGenericMotionEvent(event)) {
            return true
        }
        return super.dispatchGenericMotionEvent(event)
    }

    private fun setupInGameDrawer() {
        drawerLayout.setDrawerLockMode(DrawerLayout.LOCK_MODE_LOCKED_CLOSED)
        drawerLayout.addDrawerListener(object : DrawerLayout.SimpleDrawerListener() {
            override fun onDrawerSlide(drawerView: View, slideOffset: Float) {
                releaseOverlayTouches()
                if (slideOffset > 0f) {
                    surfaceInputOverlay.visibility = View.INVISIBLE
                }
            }

            override fun onDrawerOpened(drawerView: View) {
                drawerLayout.setDrawerLockMode(DrawerLayout.LOCK_MODE_UNLOCKED)
                updatePauseLabel()
                drawerMenuItems().first().requestFocus()
            }

            override fun onDrawerClosed(drawerView: View) {
                releaseDrawerStick()
                drawerLayout.setDrawerLockMode(savedDrawerLockMode())
                updateInputOverlayVisibility()
            }
        })
        pauseItem.setOnClickListener { togglePause() }
        pausedIcon.contentDescription = tr("Unpause emulation")
        findViewById<TextView>(R.id.menu_settings).text = tr("Settings")
        findViewById<TextView>(R.id.menu_exit).text = tr("Exit emulation")
        findViewById<TextView>(R.id.menu_save_state).text = tr("Quick save")
        findViewById<TextView>(R.id.menu_load_state).text = tr("Load recent state")
        findViewById<View>(R.id.menu_save_state).setOnClickListener {
            drawerLayout.closeDrawers()
            saveState()
        }
        findViewById<View>(R.id.menu_load_state).setOnClickListener {
            drawerLayout.closeDrawers()
            chooseState()
        }
        findViewById<View>(R.id.menu_settings).setOnClickListener {
            drawerLayout.closeDrawers()
            startActivity(Intent(this, SettingsActivity::class.java))
        }
        lockDrawerItem.setOnClickListener { toggleDrawerLock() }
        findViewById<View>(R.id.menu_exit).setOnClickListener {
            drawerLayout.closeDrawers()
            exitGame()
        }
        updatePauseLabel()
        updateLockDrawerLabel()
    }

    private fun saveState() {
        runStateWork(tr("Saving the state..."), tr("State saved"), tr("The state of the game could not be saved.")) {
            NativeLibrary.saveState()
        }
    }

    private fun chooseState() {
        val states = NativeLibrary.getSaveStates()
        if (states.isEmpty()) {
            Toast.makeText(this, tr("No saved states for this game"), Toast.LENGTH_SHORT).show()
            return
        }
        val format = DateFormat.getDateTimeInstance(DateFormat.MEDIUM, DateFormat.SHORT)
        val dates = states.map { format.format(Date(it * 1000)) }.toTypedArray()
        var chosen = 0
        AlertDialog.Builder(this)
            .setTitle(tr("Load state"))
            .setSingleChoiceItems(dates, chosen) { _, index -> chosen = index }
            .setPositiveButton(tr("Load state")) { _, _ -> loadState(states[chosen]) }
            .setNegativeButton(tr("Cancel"), null)
            .show()
    }

    private fun loadState(time: Long) {
        runStateWork(tr("Loading the state..."), tr("State loaded"), tr("The state of the game could not be loaded.")) {
            NativeLibrary.loadState(time)
        }
    }

    private fun runStateWork(started: String, done: String, failed: String, work: () -> String) {
        Toast.makeText(this, started, Toast.LENGTH_SHORT).show()
        executor.execute {
            if (!ownsSession()) {
                return@execute
            }
            val error = work()
            runOnUiThread {
                if (isFinishing || isDestroyed) {
                    return@runOnUiThread
                }
                if (!NativeLibrary.isPaused()) {
                    clearPausedFrame()
                }
                updatePauseLabel()
                if (error.isEmpty()) {
                    Toast.makeText(this, done, Toast.LENGTH_SHORT).show()
                } else {
                    AlertDialog.Builder(this)
                        .setMessage(failed + "\n\n" + tr(error))
                        .setPositiveButton(tr("OK"), null)
                        .show()
                }
            }
        }
    }

    private fun exitGame() {
        if (isFinishing) {
            return
        }
        explicitExit = true
        if (sessionOwner === sessionToken) {
            activeGamePath = null
        }
        clearPausedFrame()
        finish()
    }

    private fun showLoading() {
        stopPerfOverlay()
        loadingIndicator.visibility = View.VISIBLE
        hideLoadingIfFirstFrame()
    }

    private fun showApplets(shown: Boolean) {
        if (shown == appletsShown) {
            return
        }
        appletsShown = shown
        if (shown) {
            loadingIndicator.visibility = View.GONE
        } else if (!NativeLibrary.getSettingBool(NXCoreSetting.DisplayedFrames)) {
            loadingIndicator.visibility = View.VISIBLE
        }
        updatePauseLabel()
    }

    private fun togglePause() {
        if (NativeLibrary.isPaused()) {
            NativeLibrary.unpauseEmulation()
            clearPausedFrame()
        } else {
            resumeAfterBackground.set(false)
            NativeLibrary.pauseEmulation()
            capturePausedFrame()
        }
        updatePauseLabel()
    }

    private fun updatePauseLabel() {
        val paused = NativeLibrary.isPaused()
        pauseItem.text = if (paused) tr("Unpause emulation") else tr("Pause emulation")
        if (::pausedIcon.isInitialized) {
            pausedIcon.visibility = if (paused) View.VISIBLE else View.GONE
        }
        if (::pausedFrameImage.isInitialized) {
            val frame = if (paused) pausedFrame else null
            pausedFrameImage.setImageBitmap(frame)
            pausedFrameImage.visibility = if (frame != null) View.VISIBLE else View.GONE
        }
        appletSurface.visibility = if (appletsShown && !paused) View.VISIBLE else View.GONE
        updateInputOverlayVisibility()
    }

    private fun updateInputOverlayVisibility() {
        if (!::surfaceInputOverlay.isInitialized || !::drawerLayout.isInitialized || !::loadingIndicator.isInitialized) {
            return
        }
        val show = !appletsShown &&
            loadingIndicator.visibility != View.VISIBLE &&
            !drawerLayout.isDrawerOpen(Gravity.START) &&
            !NativeLibrary.isPaused()
        if (!show && surfaceInputOverlay.visibility == View.VISIBLE) {
            releaseOverlayTouches()
        }
        surfaceInputOverlay.visibility = if (show) View.VISIBLE else View.INVISIBLE
    }

    private fun capturePausedFrame() {
        if (!captureInFlight.compareAndSet(false, true)) {
            return
        }
        executor.execute {
            try {
                val width = NativeLibrary.getAppletCaptureWidth()
                val height = NativeLibrary.getAppletCaptureHeight()
                val frame = NativeLibrary.getAppletCaptureBuffer()
                val expected = width * height * 4
                if (width <= 0 || height <= 0 || frame.size < expected) {
                    return@execute
                }
                val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
                bitmap.copyPixelsFromBuffer(ByteBuffer.wrap(frame, 0, expected))
                val previous = pausedFrame
                pausedFrame = bitmap
                Handler(Looper.getMainLooper()).post {
                    frameListener?.invoke()
                    if (previous != null && previous !== pausedFrame) {
                        previous.recycle()
                    }
                }
            } finally {
                captureInFlight.set(false)
            }
        }
    }

    private fun clearPausedFrame() {
        val previous = pausedFrame
        pausedFrame = null
        if (::pausedFrameImage.isInitialized) {
            pausedFrameImage.setImageDrawable(null)
            pausedFrameImage.visibility = View.GONE
        }
        previous?.recycle()
    }

    private fun startMotionSensors() {
        val sensorManager = getSystemService(Context.SENSOR_SERVICE) as SensorManager
        motionTimestamp = 0L
        sensorManager.getDefaultSensor(Sensor.TYPE_GYROSCOPE)?.let {
            sensorManager.registerListener(this, it, SensorManager.SENSOR_DELAY_GAME)
        }
        sensorManager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER)?.let {
            sensorManager.registerListener(this, it, SensorManager.SENSOR_DELAY_GAME)
        }
    }

    private fun stopMotionSensors() {
        val sensorManager = getSystemService(Context.SENSOR_SERVICE) as SensorManager
        sensorManager.unregisterListener(this)
    }

    override fun onSensorChanged(event: SensorEvent) {
        val values = event.values
        val rotation = displayRotation()
        val screenX = screenAxisX(values, rotation)
        val screenY = screenAxisY(values, rotation)
        if (event.sensor.type == Sensor.TYPE_GYROSCOPE) {
            motionGyro[0] = screenX / RADIANS_PER_ROTATION
            motionGyro[1] = screenY / RADIANS_PER_ROTATION
            motionGyro[2] = values[2] / RADIANS_PER_ROTATION
            return
        }
        if (event.sensor.type != Sensor.TYPE_ACCELEROMETER) {
            return
        }
        // The Switch reports acceleration with the opposite sign to Android
        motionAccel[0] = -screenX / SensorManager.GRAVITY_EARTH
        motionAccel[1] = -screenY / SensorManager.GRAVITY_EARTH
        motionAccel[2] = -values[2] / SensorManager.GRAVITY_EARTH

        // One sample per accelerometer reading, carrying the latest gyro reading
        val previousTimestamp = motionTimestamp
        motionTimestamp = event.timestamp
        if (previousTimestamp == 0L) {
            return
        }
        val deltaMicroseconds = (event.timestamp - previousTimestamp) / 1000
        for (player in MOTION_PLAYER_INDICES) {
            NativeInput.onDeviceMotionEvent(
                player,
                deltaMicroseconds,
                motionGyro[0],
                motionGyro[1],
                motionGyro[2],
                motionAccel[0],
                motionAccel[1],
                motionAccel[2],
            )
        }
    }

    override fun onAccuracyChanged(sensor: Sensor, accuracy: Int) {}

    // Sensors report along the device's natural orientation, which is portrait on phones and landscape on tablets.
    private fun screenAxisX(values: FloatArray, rotation: Int): Float =
        when (rotation) {
            Surface.ROTATION_90 -> -values[1]
            Surface.ROTATION_180 -> -values[0]
            Surface.ROTATION_270 -> values[1]
            else -> values[0]
        }

    private fun screenAxisY(values: FloatArray, rotation: Int): Float =
        when (rotation) {
            Surface.ROTATION_90 -> values[0]
            Surface.ROTATION_180 -> -values[1]
            Surface.ROTATION_270 -> -values[0]
            else -> values[1]
        }

    @Suppress("DEPRECATION")
    private fun displayRotation(): Int =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            display?.rotation ?: Surface.ROTATION_0
        } else {
            windowManager.defaultDisplay.rotation
        }

    private fun releaseOverlayTouches() {
        val event = MotionEvent.obtain(
            SystemClock.uptimeMillis(),
            SystemClock.uptimeMillis(),
            MotionEvent.ACTION_UP,
            0f,
            0f,
            0,
        )
        surfaceInputOverlay.dispatchTouchEvent(event)
        event.recycle()
    }

    private fun savedDrawerLockMode(): Int {
        return if (NativeLibrary.getSettingBool(NXUISetting.LockDrawer)) {
            DrawerLayout.LOCK_MODE_LOCKED_CLOSED
        } else {
            DrawerLayout.LOCK_MODE_UNLOCKED
        }
    }

    private fun toggleDrawerLock() {
        NativeLibrary.setSettingBool(NXUISetting.LockDrawer, !NativeLibrary.getSettingBool(NXUISetting.LockDrawer))
        updateLockDrawerLabel()
        NativeConfig.saveGlobalConfig()
    }

    private fun updateLockDrawerLabel() {
        lockDrawerItem.text = if (savedDrawerLockMode() == DrawerLayout.LOCK_MODE_LOCKED_CLOSED) tr("Unlock drawer") else tr("Lock drawer")
    }

    private fun drawerMenuItems(): List<View> {
        return listOf(
            findViewById(R.id.menu_pause),
            findViewById(R.id.menu_save_state),
            findViewById(R.id.menu_load_state),
            findViewById(R.id.menu_settings),
            findViewById(R.id.menu_lock_drawer),
            findViewById(R.id.menu_exit),
        )
    }

    private fun handleDrawerPad(event: KeyEvent) {
        val down = event.action == KeyEvent.ACTION_DOWN
        when (event.keyCode) {
            KeyEvent.KEYCODE_BUTTON_B -> {
                if (down && event.repeatCount == 0) {
                    drawerLayout.closeDrawer(Gravity.START)
                }
            }
            KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_DPAD_CENTER, KeyEvent.KEYCODE_ENTER -> {
                if (down && event.repeatCount == 0) {
                    currentDrawerItem().performClick()
                }
            }
            KeyEvent.KEYCODE_DPAD_UP -> if (down) moveDrawerFocus(-1)
            KeyEvent.KEYCODE_DPAD_DOWN -> if (down) moveDrawerFocus(1)
        }
    }

    private fun handleDrawerStick(event: MotionEvent) {
        val y = when {
            event.getAxisValue(MotionEvent.AXIS_Y) > DRAWER_STICK_DEADZONE -> 1
            event.getAxisValue(MotionEvent.AXIS_Y) < -DRAWER_STICK_DEADZONE -> -1
            else -> 0
        }
        if (y == drawerStickY) {
            return
        }
        drawerStickY = y
        perfStatsHandler.removeCallbacks(drawerStickRepeat)
        if (y == 0) {
            return
        }
        moveDrawerFocus(y)
        perfStatsHandler.postDelayed(drawerStickRepeat, DRAWER_REPEAT_MS)
    }

    private fun releaseDrawerStick() {
        drawerStickY = 0
        perfStatsHandler.removeCallbacks(drawerStickRepeat)
    }

    private fun moveDrawerFocus(delta: Int) {
        val items = drawerMenuItems()
        if (items.isEmpty()) {
            return
        }
        val current = items.indexOfFirst { it.hasFocus() }.let { if (it < 0) 0 else it }
        items[(current + delta).coerceIn(0, items.lastIndex)].requestFocus()
    }

    private fun currentDrawerItem(): View {
        val items = drawerMenuItems()
        return items.firstOrNull { it.hasFocus() } ?: items.first().also { it.requestFocus() }
    }

    private fun hideLoadingIfFirstFrame() {
        if (NativeLibrary.getSettingBool(NXCoreSetting.DisplayedFrames)) {
            stopAnimatedDrawables()
            loadingIndicator.visibility = View.GONE
            startPerfOverlay()
            updateInputOverlayVisibility()
            drawerLayout.setDrawerLockMode(savedDrawerLockMode())
            updateInputOverlayLayout()
            surfaceInputOverlay.refreshControls()
        }
    }

    private fun startPerfOverlay() {
        if (perfStatsUpdater != null) {
            return
        }
        showFpsText.visibility = View.VISIBLE
        showDeviceText.visibility = View.VISIBLE
        val updater = object : Runnable {
            override fun run() {
                if (isDestroyed) {
                    return
                }
                val stats = NativeLibrary.getPerfStats()
                val fps = if (stats.size > 1) stats[1] else 0.0
                val shaders = NativeLibrary.getShadersBuilding()
                var fpsLine = String.format(Locale.US, "FPS: %.1f", fps)
                if (shaders > 0) {
                    fpsLine += " | " + trCount("Building %n shader", "Building %n shaders", shaders.toLong())
                }
                showFpsText.text = fpsLine
                showDeviceText.text = deviceOverlayLine()
                perfStatsHandler.postDelayed(this, 800)
            }
        }
        perfStatsUpdater = updater
        perfStatsHandler.post(updater)
    }

    private fun stopPerfOverlay() {
        perfStatsUpdater?.let { perfStatsHandler.removeCallbacks(it) }
        perfStatsUpdater = null
    }

    private fun updateInputOverlayLayout() {
        surfaceInputOverlay.layout =
            if (resources.configuration.orientation == Configuration.ORIENTATION_PORTRAIT) {
                OverlayLayout.Portrait
            } else {
                OverlayLayout.Landscape
            }
    }

    private fun cacheDeviceOverlayInfo() {
        overlayAppVersion = NativeLibrary.getAppVersion()
        overlayPhoneModel = Build.MODEL.ifBlank { "N/A" }
        overlaySoc = if (Build.VERSION.SDK_INT >= 31 && Build.SOC_MODEL.isNotBlank()) {
            Build.SOC_MODEL
        } else {
            Build.HARDWARE.ifBlank { "N/A" }
        }
    }

    private fun deviceOverlayLine(): String {
        val firmware = NativeLibrary.getFirmwareVersion().ifBlank { "N/A" }
        return listOf(
            overlayAppVersion,
            overlayPhoneModel,
            overlaySoc,
            firmware,
        ).joinToString(" | ")
    }

    private fun loadRomInfo(path: String, programId: Long) {
        try {
            val json = JSONObject(NativeLibrary.queryRomInfo(path, programId))
            val title = json.optString("title")
            val icon = json.optString("icon")
            val logo = json.optString("logo")
            val banner = json.optString("banner")
            runOnUiThread {
                if (isDestroyed) {
                    return@runOnUiThread
                }
                if (title.isNotEmpty()) {
                    loadingTitle.text = title
                }
                applyLoadingArtwork(logo, banner, icon)
            }
        } catch (e: Exception) {
            Log.w(TAG, "queryRomInfo failed", e)
        }
    }

    private fun applyLoadingArtwork(logo: String, banner: String, icon: String) {
        applyImage(loadingCornerLogo, logo, hideIfEmpty = true)
        applyImage(loadingCornerBanner, banner, hideIfEmpty = true)
        if (icon.isNotEmpty()) {
            applyImage(loadingImage, icon, hideIfEmpty = false)
        }
    }

    private fun applyImage(imageView: ImageView, base64: String?, hideIfEmpty: Boolean) {
        if (base64.isNullOrEmpty()) {
            if (hideIfEmpty) {
                imageView.visibility = View.GONE
            }
            return
        }
        val drawable = decodeDrawable(base64)
        if (drawable == null) {
            if (hideIfEmpty) {
                imageView.visibility = View.GONE
            }
            return
        }
        (imageView.drawable as? AnimatedImageDrawable)?.stop()
        imageView.setImageDrawable(drawable)
        (drawable as? AnimatedImageDrawable)?.start()
        imageView.visibility = View.VISIBLE
    }

    private fun decodeDrawable(base64: String): Drawable? {
        return try {
            val bytes = Base64.decode(base64, Base64.DEFAULT)
            try {
                ImageDecoder.decodeDrawable(ImageDecoder.createSource(ByteBuffer.wrap(bytes))) { decoder, _, _ ->
                    decoder.allocator = ImageDecoder.ALLOCATOR_SOFTWARE
                }
            } catch (_: Exception) {
                val bitmap = BitmapFactory.decodeByteArray(bytes, 0, bytes.size) ?: return null
                BitmapDrawable(resources, bitmap)
            }
        } catch (e: Exception) {
            Log.w(TAG, "Failed to decode loading image", e)
            null
        }
    }

    private fun stopAnimatedDrawables() {
        listOf(loadingCornerLogo, loadingCornerBanner, loadingImage).forEach { view ->
            (view.drawable as? AnimatedImageDrawable)?.stop()
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) = Unit

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (width > 0 && height > 0) {
            attachSurface(holder.surface)
        }
    }

    // Starts the intent's game on this surface, or just hands the surface over when that game already runs here.
    // Starting a game unloads whatever the native session ran before, so a switch never overlaps two systems.
    private fun attachSurface(surface: Surface) {
        val path = intent.getStringExtra(EXTRA_GAME_PATH)
        if (path.isNullOrEmpty()) {
            Log.e(TAG, "Missing EXTRA_GAME_PATH")
            finish()
            return
        }
        val programId = intent.getLongExtra(EXTRA_PROGRAM_ID, 0L)
        val ratio = resources.displayMetrics.density
        executor.execute {
            try {
                if (ownsSession() && path == runningPath && programId == runningProgramId) {
                    NativeLibrary.surfaceChanged(surface)
                } else {
                    sessionOwner = sessionToken
                    nativeSurfaceSessionOpen.set(false)
                    runningPath = null
                    if (!NativeLibrary.emulationSurfaceReady(surface, ratio, path, programId)) {
                        Log.e(TAG, "emulationSurfaceReady returned false")
                        sessionOwner = null
                        activeGamePath = null
                        runOnUiThread { failedToStart() }
                        return@execute
                    }
                    nativeSurfaceSessionOpen.set(true)
                    runningPath = path
                    runningProgramId = programId
                    activeGamePath = path
                    activeProgramId = programId
                    InputHandler.updateControllerData()
                }
                unpauseIfBackgrounded()
                runOnUiThread { updatePauseLabel() }
            } catch (e: Throwable) {
                Log.e(TAG, "surfaceChanged failed", e)
                if (!nativeSurfaceSessionOpen.get()) {
                    runOnUiThread { failedToStart() }
                }
            }
        }
    }

    private fun failedToStart() {
        if (!isFinishing) {
            Toast.makeText(this, tr("Could not start this game."), Toast.LENGTH_LONG).show()
            finish()
        }
    }

    private fun ownsSession() = nativeSurfaceSessionOpen.get() && sessionOwner === sessionToken

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        try {
            executor.submit {
                if (ownsSession()) {
                    NativeLibrary.emulationSurfaceDestroyed()
                }
            }.get(120, TimeUnit.SECONDS)
        } catch (e: Exception) {
            Log.e(TAG, "emulationSurfaceDestroyed failed", e)
        }
    }

    override fun onDestroy() {
        if (frameListener === pausedFrameListener) {
            frameListener = null
        }
        NativeLibrary.removeSettingChangedListener(settingChangedListener)
        NativeLibrary.removeProgramEventListener(programEventListener)
        NativeLibrary.removeAppletsShownListener(appletsShownListener)
        stopPerfOverlay()
        stopAnimatedDrawables()
        // A newer EmulationActivity may already own the native session: only the owner stops it.
        try {
            executor.submit {
                if (explicitExit && ownsSession()) {
                    NativeLibrary.emulationStopped()
                }
                nativeSurfaceSessionOpen.set(false)
                if (sessionOwner === sessionToken) {
                    sessionOwner = null
                }
            }.get(60, TimeUnit.SECONDS)
        } catch (e: Exception) {
            Log.e(TAG, "onDestroy native teardown failed", e)
            nativeSurfaceSessionOpen.set(false)
        }
        super.onDestroy()
    }

    private fun unpauseIfBackgrounded() {
        if (resumeAfterBackground.compareAndSet(true, false)) {
            NativeLibrary.unpauseEmulation()
            runOnUiThread {
                clearPausedFrame()
                updatePauseLabel()
            }
        }
    }

    companion object {
        // One thread for every native session call, shared by all EmulationActivity instances so a closing
        // instance's teardown and the next instance's start run in order.
        private val nativeExecutor = Executors.newSingleThreadExecutor { r ->
            Thread(r, "nxemu-emu").apply { isDaemon = true }
        }
        @Volatile
        private var sessionOwner: Any? = null
        private val resumeAfterBackground = AtomicBoolean(false)
        private val RADIANS_PER_ROTATION = (2.0 * Math.PI).toFloat()
        // Player 1 and handheld
        private val MOTION_PLAYER_INDICES = intArrayOf(0, 8)
        var activeGamePath: String? = null
        var activeProgramId = 0L
        var pausedFrame: Bitmap? = null
        var frameListener: (() -> Unit)? = null
        const val EXTRA_GAME_PATH = "org.nxemu.EXTRA_GAME_PATH"
        const val EXTRA_PROGRAM_ID = "org.nxemu.EXTRA_PROGRAM_ID"
        private const val TAG = "NxEmu-Emulation"
        private const val DRAWER_REPEAT_MS = 220L
        private const val DRAWER_STICK_DEADZONE = 0.5f
    }
}
