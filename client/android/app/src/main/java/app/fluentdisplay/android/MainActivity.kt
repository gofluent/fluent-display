package app.fluentdisplay.android

import android.app.Activity
import android.app.AlertDialog
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.SharedPreferences
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.Typeface
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.util.TypedValue
import android.view.Gravity
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.Button
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import org.json.JSONObject
import java.util.Locale
import java.util.UUID

/** SurfaceView that preserves the video aspect ratio inside its parent. */
class AspectSurfaceView(context: Context) : SurfaceView(context), SurfaceHolder.Callback {
    var aspect = 16.0 / 9.0
        set(value) {
            field = value
            requestLayout()
        }
    @Volatile var surfaceReady = false
        private set

    init {
        holder.addCallback(this)
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        android.util.Log.i("FluentDisplayUi", "SurfaceView size ${w}x${h} (old ${oldw}x${oldh})")
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        // Full-bleed: the decoder scales the frame to fill the entire surface, matching the
        // requested stream resolution (the host creates a virtual display with the tablet's
        // native resolution, so there is no distortion).
        setMeasuredDimension(MeasureSpec.getSize(widthMeasureSpec), MeasureSpec.getSize(heightMeasureSpec))
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        surfaceReady = true
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        surfaceReady = false
    }
}

class MainActivity : Activity() {
    private lateinit var prefs: SharedPreferences
    private val handler = Handler(Looper.getMainLooper())

    private lateinit var surfaceView: AspectSurfaceView
    private lateinit var overlayView: TextView
    private lateinit var controlsBar: LinearLayout
    private lateinit var hostEdit: EditText
    private lateinit var portEdit: EditText
    private lateinit var connectButton: Button
    private lateinit var overlayButton: Button
    private lateinit var clipSendButton: Button
    private lateinit var clipGetButton: Button
    private lateinit var profileButton: Button
    private lateinit var usbButton: Button
    private lateinit var discoveredView: TextView
    private lateinit var statusView: TextView

    private var discovery: MdnsDiscovery? = null
    private var discoveredHosts: List<MdnsDiscovery.Host> = emptyList()

    private var depacketizer: RtpDepacketizer? = null
    private var rtp: RtpReceiver? = null
    private var decoder: VideoDecoder? = null
    private var control: ControlClient? = null

    @Volatile private var connected = false
    @Volatile private var connecting = false
    @Volatile private var userDisconnected = false
    private var sessionGeneration = 0
    private var currentHost = ""
    private var currentPort = 47800
    private var reconnectAttempts = 0
    private var lastKeyframeRequestNanos = 0L
    private var wifiLock: WifiManager.WifiLock? = null
    private var pendingPairingPin: String = ""
    private var usbMode: Boolean = false
    private var pairingDialogShowing = false
    private var fallbackTailscaleHost = ""
    private var streamingSinceNanos = 0L
    private var triedTailscaleFallback = false

    // Metrics state (accessed on main thread via statsUpdater, and read from control thread for feedback).
    private var lastDepStats = RtpDepacketizer.Stats(0, 0, 0, 0, 0, 0, 0, 0.0, 0)
    private var lastDecoderSnapshot = VideoDecoder.Snapshot(0, 0, 0, 0.0, 0.0, 0.0, 0.0, "?", 0, 0)
    private var lastSampleNanos = System.nanoTime()
    @Volatile private var feedbackMetrics = ControlClient.ClientMetrics(0.0, 0.0, 0.0, 0.0, 0, 0.0, 0.0)

    @Volatile private var ovHostName = "-"
    @Volatile private var ovCodec = "-"
    @Volatile private var ovWidth = 0
    @Volatile private var ovHeight = 0
    @Volatile private var ovFpsTarget = 0
    @Volatile private var ovFps = 0.0
    @Volatile private var ovDecodeFps = 0.0
    @Volatile private var ovBitrateKbps = 0.0
    @Volatile private var ovDecodeMs = 0.0
    @Volatile private var ovRenderMs = 0.0
    @Volatile private var ovQueueMs = 0.0
    @Volatile private var ovE2eMs = 0.0
    @Volatile private var ovLoss = 0.0
    @Volatile private var ovJitter = 0.0
    @Volatile private var ovRtt = 0.0
    @Volatile private var ovDropped = 0
    @Volatile private var ovDecoder = "?"

    private data class Profile(val label: String, val width: Int, val height: Int, val fps: Int, val bitrateKbps: Int, val maxBitrateKbps: Int)
    private val profiles = listOf(
        Profile("720p60", 1280, 720, 60, 12000, 20000),
        Profile("720p30", 1280, 720, 30, 3500, 8000),
        Profile("1080p60", 1920, 1080, 60, 15000, 25000)
    )

    private fun selectedProfile(): Profile {
        val idx = prefs.getInt("profileIndex", 0).coerceIn(0, profiles.size - 1)
        return profiles[idx]
    }

    private val hideControlsRunnable = Runnable {
        controlsBar.visibility = View.GONE
        discoveredView.visibility = View.GONE
        statusView.visibility = View.GONE
    }

    private val autoConnectRunnable = Runnable {
        if (userDisconnected || connected || connecting) return@Runnable
        if (usbMode) {
            connectTo("127.0.0.1", 47800)
            return@Runnable
        }
        val discovered = discoveredHosts.firstOrNull()
        if (discovered != null) {
            connectTo(discovered.host, discovered.port)
        } else {
            val host = hostEdit.text.toString().trim()
            val port = portEdit.text.toString().toIntOrNull() ?: 47800
            if (host.isNotEmpty()) connectTo(host, port)
        }
    }

    private val reconnectRunnable = Runnable {
        if (userDisconnected || connected || connecting) return@Runnable
        if (usbMode) {
            connectTo("127.0.0.1", 47800)
            return@Runnable
        }
        val discovered = discoveredHosts.firstOrNull()
        val host = discovered?.host ?: currentHost.ifEmpty { hostEdit.text.toString().trim() }
        val port = discovered?.port ?: currentPort
        if (host.isNotEmpty()) {
            connectTo(host, port)
        }
    }

    private val statsUpdater = object : Runnable {
        override fun run() {
            updateMetrics()
            if (overlayView.visibility == View.VISIBLE) {
                overlayView.text = buildOverlayText()
            }
            handler.postDelayed(this, 500)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        prefs = getSharedPreferences("fluent_display", MODE_PRIVATE)
        usbMode = prefs.getBoolean("usbAdb", false)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        buildUi()
        window.decorView.post { hideSystemBars() }

        val initialHost = prefs.getString("lastHost", "100.64.0.1") ?: "100.64.0.1"
        val initialPort = prefs.getInt("lastPort", 47800)
        hostEdit.setText(initialHost)
        portEdit.setText(initialPort.toString())
        currentHost = initialHost
        currentPort = initialPort
        overlayView.visibility = if (prefs.getBoolean("overlay", false)) View.VISIBLE else View.GONE

        startDiscovery()
        showControlsTemporarily()
        handler.post(statsUpdater)
        handler.postDelayed(autoConnectRunnable, 2200)
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) hideSystemBars()
    }

    private fun hideSystemBars() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            try {
                window.setDecorFitsSystemWindows(false)
                val controller = window.decorView.windowInsetsController ?: window.insetsController
                controller?.let {
                    it.hide(WindowInsets.Type.systemBars())
                    it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
                }
            } catch (_: Exception) {
            }
            @Suppress("DEPRECATION")
            window.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                    View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION or
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                )
        } else {
            @Suppress("DEPRECATION")
            window.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                    View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION or
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                )
        }
    }

    private fun dp(value: Int): Int = TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value.toFloat(), resources.displayMetrics).toInt()

    private fun buildUi() {
        val root = FrameLayout(this)
        root.setBackgroundColor(Color.BLACK)

        surfaceView = AspectSurfaceView(this)
        surfaceView.setOnClickListener {
            if (controlsBar.visibility == View.VISIBLE) {
                controlsBar.visibility = View.GONE
            } else {
                showControlsTemporarily()
            }
        }
        root.addView(surfaceView, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT, Gravity.CENTER))

        overlayView = TextView(this).apply {
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.argb(165, 0, 0, 0))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            typeface = Typeface.MONOSPACE
            setPadding(dp(12), dp(8), dp(12), dp(8))
            text = "FLUENT DISPLAY"
        }
        root.addView(overlayView, FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP or Gravity.START).apply {
            setMargins(dp(10), dp(10), dp(10), dp(10))
        })

        controlsBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setBackgroundColor(Color.argb(210, 24, 24, 24))
            setPadding(dp(10), dp(6), dp(10), dp(6))
        }
        controlsBar.addView(TextView(this).apply {
            text = "Mac IP"
            setTextColor(Color.WHITE)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            setPadding(0, 0, dp(6), 0)
        })
        hostEdit = EditText(this).apply {
            setTextColor(Color.WHITE)
            setHintTextColor(Color.GRAY)
            hint = "100.64.0.1"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            setSingleLine()
            inputType = InputType.TYPE_CLASS_TEXT
            setBackgroundColor(Color.DKGRAY)
            layoutParams = LinearLayout.LayoutParams(dp(190), ViewGroup.LayoutParams.WRAP_CONTENT)
        }
        controlsBar.addView(hostEdit)
        controlsBar.addView(TextView(this).apply {
            text = " Poort "
            setTextColor(Color.WHITE)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
        })
        portEdit = EditText(this).apply {
            setTextColor(Color.WHITE)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            setSingleLine()
            inputType = InputType.TYPE_CLASS_NUMBER
            setBackgroundColor(Color.DKGRAY)
            layoutParams = LinearLayout.LayoutParams(dp(70), ViewGroup.LayoutParams.WRAP_CONTENT)
        }
        controlsBar.addView(portEdit)
        val accent = Color.parseColor("#C8FF00")
        val accentStates = ColorStateList.valueOf(accent)
        connectButton = Button(this).apply {
            text = "Connect"
            setOnClickListener { onConnectClicked() }
            textSize = 13f
            backgroundTintList = accentStates
            setTextColor(Color.BLACK)
        }
        controlsBar.addView(connectButton)
        overlayButton = Button(this).apply {
            text = "Overlay"
            setOnClickListener { toggleOverlay() }
            textSize = 13f
            backgroundTintList = accentStates
            setTextColor(Color.BLACK)
        }
        controlsBar.addView(overlayButton)
        clipSendButton = Button(this).apply {
            text = "Clip → Mac"
            textSize = 12f
            backgroundTintList = accentStates
            setTextColor(Color.BLACK)
            setPadding(dp(8), 0, dp(8), 0)
            setOnClickListener {
                val cm = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                val text = cm.primaryClip?.getItemAt(0)?.coerceToText(this@MainActivity)?.toString().orEmpty()
                if (text.isNotEmpty()) {
                    control?.sendClipboardSet(text)
                    Toast.makeText(this@MainActivity, "Clipboard naar Mac gestuurd", Toast.LENGTH_SHORT).show()
                }
            }
        }
        controlsBar.addView(clipSendButton)
        clipGetButton = Button(this).apply {
            text = "Mac → Clip"
            textSize = 12f
            backgroundTintList = accentStates
            setTextColor(Color.BLACK)
            setPadding(dp(8), 0, dp(8), 0)
            setOnClickListener { control?.sendClipboardGet() }
        }
        controlsBar.addView(clipGetButton)
        profileButton = Button(this).apply {
            text = "Profiel: ${selectedProfile().label}"
            textSize = 12f
            backgroundTintList = accentStates
            setTextColor(Color.BLACK)
            setPadding(dp(8), 0, dp(8), 0)
            setOnClickListener {
                val next = (prefs.getInt("profileIndex", 0) + 1) % profiles.size
                prefs.edit().putInt("profileIndex", next).apply()
                profileButton.text = "Profiel: ${profiles[next].label}"
                if (connected || connecting) {
                    val host = currentHost
                    val port = currentPort
                    stopSession(sendStop = true)
                    connectTo(host, port)
                }
            }
        }
        controlsBar.addView(profileButton)
        usbButton = Button(this).apply {
            text = if (usbMode) "USB/ADB: aan" else "USB/ADB: uit"
            textSize = 12f
            backgroundTintList = accentStates
            setTextColor(Color.BLACK)
            setPadding(dp(8), 0, dp(8), 0)
            setOnClickListener {
                usbMode = !usbMode
                prefs.edit().putBoolean("usbAdb", usbMode).apply()
                usbButton.text = if (usbMode) "USB/ADB: aan" else "USB/ADB: uit"
                val host = if (usbMode) "127.0.0.1" else currentHost
                val port = if (usbMode) 47800 else currentPort
                if (usbMode) hostEdit.setText("127.0.0.1")
                if (connected || connecting) {
                    stopSession(sendStop = true)
                    connectTo(host, port)
                }
            }
        }
        controlsBar.addView(usbButton)
        root.addView(controlsBar, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP))

        discoveredView = TextView(this).apply {
            setTextColor(Color.parseColor("#C8FF00"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            setBackgroundColor(Color.argb(170, 0, 0, 0))
            setPadding(dp(10), dp(6), dp(10), dp(6))
            text = "mDNS: zoeken…"
        }
        root.addView(discoveredView, FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP or Gravity.START).apply {
            setMargins(dp(10), dp(60), dp(10), 0)
        })

        statusView = TextView(this).apply {
            setTextColor(Color.LTGRAY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            setBackgroundColor(Color.argb(170, 0, 0, 0))
            setPadding(dp(10), dp(5), dp(10), dp(5))
            text = "Gereed"
        }
        root.addView(statusView, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM))

        setContentView(root)
        root.post {
            val b = windowManager.currentWindowMetrics.bounds
            android.util.Log.i("FluentDisplayUi", "root=${root.width}x${root.height} decor=${window.decorView.width}x${window.decorView.height} bounds=${b.width()}x${b.height()}")
        }
    }

    private fun toggleOverlay() {
        val visible = overlayView.visibility == View.VISIBLE
        overlayView.visibility = if (visible) View.GONE else View.VISIBLE
        prefs.edit().putBoolean("overlay", !visible).apply()
        if (!visible) overlayView.text = buildOverlayText()
    }

    private fun showControlsTemporarily() {
        controlsBar.visibility = View.VISIBLE
        discoveredView.visibility = View.VISIBLE
        statusView.visibility = View.VISIBLE
        handler.removeCallbacks(hideControlsRunnable)
        handler.postDelayed(hideControlsRunnable, 3500)
    }

    private fun startDiscovery() {
        val mdns = MdnsDiscovery(this) { hosts ->
            runOnUiThread {
                discoveredHosts = hosts
                val ts = hosts.firstOrNull()?.txt?.get("ts")?.trim().orEmpty()
                if (ts.isNotEmpty()) fallbackTailscaleHost = ts
                updateDiscoveredUi()
                if (!usbMode && !userDisconnected && !connected && !connecting && hosts.isNotEmpty()) {
                    val h = hosts.first()
                    if (h.host != currentHost || h.port != currentPort) {
                        hostEdit.setText(h.host)
                        portEdit.setText(h.port.toString())
                    }
                    connectTo(h.host, h.port)
                }
            }
        }
        discovery = mdns
        mdns.start()
    }

    private fun updateDiscoveredUi() {
        if (discoveredHosts.isEmpty()) {
            discoveredView.text = "mDNS: geen Fluent Display-host gevonden"
            discoveredView.setOnClickListener { startDiscovery() }
        } else {
            val lines = discoveredHosts.joinToString("\n") { "${it.name} — ${it.host}:${it.port}" }
            discoveredView.text = "mDNS gevonden (tik om te verbinden):\n$lines"
            discoveredView.setOnClickListener {
                discoveredHosts.firstOrNull()?.let { h ->
                    hostEdit.setText(h.host)
                    portEdit.setText(h.port.toString())
                    connectTo(h.host, h.port)
                }
            }
        }
    }

    /** Native landscape resolution of the tablet, rounded down to even dimensions. */
    private fun deviceResolution(): Pair<Int, Int> {
        var w: Int
        var h: Int
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val bounds = windowManager.currentWindowMetrics.bounds
            w = bounds.width()
            h = bounds.height()
        } else {
            val dm = android.util.DisplayMetrics()
            @Suppress("DEPRECATION")
            windowManager.defaultDisplay.getRealMetrics(dm)
            w = dm.widthPixels
            h = dm.heightPixels
        }
        if (w < h) {
            val t = w
            w = h
            h = t
        }
        w = (w / 2) * 2
        h = (h / 2) * 2
        return Pair(w, h)
    }

    private fun showPairingDialog() {
        if (pairingDialogShowing || isFinishing) return
        pairingDialogShowing = true
        val input = EditText(this).apply {
            setHint("6-cijferige PIN")
            inputType = InputType.TYPE_CLASS_NUMBER
            setTextColor(Color.WHITE)
        }
        AlertDialog.Builder(this)
            .setTitle("Pairing PIN")
            .setMessage("Voer de 6-cijferige PIN in die op de Mac-host wordt getoond.")
            .setView(input)
            .setCancelable(false)
            .setPositiveButton("Pairen") { _, _ ->
                pairingDialogShowing = false
                pendingPairingPin = input.text.toString().trim()
                val host = currentHost.ifEmpty { hostEdit.text.toString().trim() }
                val port = currentPort
                if (host.isNotEmpty()) {
                    connectTo(host, port)
                }
            }
            .setNegativeButton("Annuleren") { _, _ ->
                pairingDialogShowing = false
                userDisconnected = true
                stopSession(sendStop = false)
            }
            .show()
    }

    private fun onConnectClicked() {
        if (connected || connecting) {
            userDisconnected = true
            stopSession(sendStop = true)
            connectButton.text = "Connect"
            statusView.text = "Losgekoppeld"
            return
        }
        val host = hostEdit.text.toString().trim()
        val port = portEdit.text.toString().toIntOrNull() ?: 47800
        if (host.isEmpty()) {
            statusView.text = "Vul een host-IP of kies een gevonden Mac"
            return
        }
        userDisconnected = false
        connectTo(host, port)
    }

    /** Keeps Wi-Fi in low-latency mode (disables power-save sleep) while streaming. */
    private fun acquireWifiLock() {
        try {
            val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
            if (wifiLock == null) {
                wifiLock = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    wm.createWifiLock(WifiManager.WIFI_MODE_FULL_LOW_LATENCY, "FluentDisplay:stream")
                } else {
                    @Suppress("DEPRECATION")
                    wm.createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "FluentDisplay:stream")
                }
                wifiLock?.setReferenceCounted(false)
            }
            wifiLock?.acquire()
        } catch (_: Exception) {
        }
    }

    private fun releaseWifiLock() {
        try {
            wifiLock?.release()
        } catch (_: Exception) {
        }
    }

    private fun recreateSurfaceView() {
        val parent = surfaceView.parent as? FrameLayout ?: return
        val index = parent.indexOfChild(surfaceView)
        parent.removeView(surfaceView)
        val fresh = AspectSurfaceView(this)
        fresh.setOnClickListener {
            if (controlsBar.visibility == View.VISIBLE) {
                controlsBar.visibility = View.GONE
                discoveredView.visibility = View.GONE
                statusView.visibility = View.GONE
            } else {
                showControlsTemporarily()
            }
        }
        parent.addView(fresh, index, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT, Gravity.CENTER))
        surfaceView = fresh
    }

    private fun connectTo(host: String, port: Int) {
        if (isFinishing || isDestroyed) return
        val effectiveHost = if (usbMode) "127.0.0.1" else host
        val effectivePort = if (usbMode) 47800 else port
        stopSession(sendStop = true)
        recreateSurfaceView()
        if (!usbMode) acquireWifiLock()
        if (host != fallbackTailscaleHost) triedTailscaleFallback = false
        streamingSinceNanos = 0L
        currentHost = effectiveHost
        currentPort = effectivePort
        userDisconnected = false
        connecting = true
        connected = false
        val gen = ++sessionGeneration
        statusView.text = if (usbMode) "Verbinden via USB/ADB (127.0.0.1:47800)…" else "Verbinden met $effectiveHost:$effectivePort…"
        connectButton.text = "Disconnect"
        if (!usbMode) prefs.edit().putString("lastHost", effectiveHost).putInt("lastPort", effectivePort).apply()

        val newDepacketizer = RtpDepacketizer()
        val newDecoder = VideoDecoder(
            surfaceProvider = {
                val s = surfaceView.holder.surface
                if (surfaceView.surfaceReady && s != null && s.isValid) s else null
            },
            onVideoSize = { w, h ->
                runOnUiThread {
                    if (gen == sessionGeneration) {
                        surfaceView.aspect = if (h > 0) w.toDouble() / h else 16.0 / 9.0
                    }
                }
            },
            onDecoderError = { err ->
                runOnUiThread {
                    if (gen != sessionGeneration) return@runOnUiThread
                    statusView.text = "Decoderfout: $err"
                    scheduleReconnect()
                }
            }
        )
        // Stream profile (720p60 by default), scaled full-bleed to the tablet panel.
        val profile = selectedProfile()
        val reqWidth = profile.width
        val reqHeight = profile.height
        newDecoder.setStreamSize(reqWidth, reqHeight)
        val lanNetwork = if (usbMode) null else activeLanNetwork()
        val newRtp = RtpReceiver(
            depacketizer = newDepacketizer,
            network = lanNetwork,
            onAccessUnit = { unit ->
                newDecoder.enqueue(unit)
            },
            onLoss = { requestKeyframeThrottled() }
        )

        val udpPort = try {
            newRtp.bind()
        } catch (e: Exception) {
            connecting = false
            statusView.text = "UDP-poort binden mislukt: ${e.message}"
            connectButton.text = "Connect"
            return
        }

        depacketizer = newDepacketizer
        decoder = newDecoder
        rtp = newRtp
        lastDepStats = newDepacketizer.snapshot()
        lastDecoderSnapshot = newDecoder.snapshot()
        lastSampleNanos = System.nanoTime()
        feedbackMetrics = ControlClient.ClientMetrics(0.0, 0.0, 0.0, 0.0, 0, 0.0, 0.0)
        ovHostName = host
        ovCodec = "H.264"
        ovDecoder = "MediaCodec"
        ovWidth = 0
        ovHeight = 0
        ovFps = 0.0
        ovDecodeFps = 0.0
        ovBitrateKbps = 0.0
        ovLoss = 0.0
        ovJitter = 0.0
        ovRtt = 0.0
        ovDropped = 0

        newDecoder.start()
        newRtp.start()

        val clientId = prefs.getString("clientId", null) ?: UUID.randomUUID().toString().also {
            prefs.edit().putString("clientId", it).apply()
        }
        val defaults = ControlClient.StartDefaults(
            width = profile.width,
            height = profile.height,
            fps = profile.fps,
            codec = "h264",
            bitrateKbps = profile.bitrateKbps,
            maxBitrateKbps = profile.maxBitrateKbps
        )
        val listener = object : ControlClient.Listener {
            override fun onConnected() {
                runOnUiThread {
                    if (gen != sessionGeneration) return@runOnUiThread
                    statusView.text = "Verbonden met $host — wachten op stream…"
                }
            }

            override fun onWelcome(hostName: String, hostId: String, supportedCodecs: List<String>, issuedToken: String?) {
                prefs.edit().putString("lastHostId", hostId).apply()
                if (issuedToken != null) {
                    prefs.edit().putString("pairingToken", issuedToken).apply()
                    pendingPairingPin = ""
                }
                runOnUiThread {
                    if (gen != sessionGeneration) return@runOnUiThread
                    ovHostName = hostName
                    statusView.text = "Verbonden met $hostName ($host) — stream starten…"
                }
            }

            override fun onStreaming(width: Int, height: Int, encodedWidth: Int, encodedHeight: Int, fps: Double, codec: String, bitrateKbps: Int, maxBitrateKbps: Int, ssrc: Long) {
                val codecEnum = RtpDepacketizer.Codec.fromName(codec)
                newDepacketizer.configure(codecEnum, ssrc)
                newDecoder.flush()
                runOnUiThread {
                    if (gen != sessionGeneration) return@runOnUiThread
                    connecting = false
                    connected = true
                    reconnectAttempts = 0
                    streamingSinceNanos = System.nanoTime()
                    ovWidth = encodedWidth
                    ovHeight = encodedHeight
                    ovFpsTarget = fps.toInt()
                    ovCodec = codecEnum.name
                    ovBitrateKbps = bitrateKbps.toDouble()
                    ovLoss = 0.0
                    ovDropped = 0
                    surfaceView.aspect = if (encodedHeight > 0) encodedWidth.toDouble() / encodedHeight else 16.0 / 9.0
                    statusView.text = "Streaming: $ovHostName — ${encodedWidth}x${encodedHeight}@${fps.toInt()} ${codecEnum.name}"
                    connectButton.text = "Disconnect"
                    showControlsTemporarily()
                }
            }

            override fun onStopped(reason: String) {
                runOnUiThread {
                    if (gen != sessionGeneration) return@runOnUiThread
                    statusView.text = "Host gestopt: $reason"
                    scheduleReconnect()
                }
            }

            override fun onError(code: String, message: String) {
                runOnUiThread {
                    if (gen != sessionGeneration) return@runOnUiThread
                    if (code == "busy") {
                        statusView.text = "Host is bezet door een andere client — opnieuw proberen…"
                        userDisconnected = false
                        scheduleReconnect()
                    } else if (code == "pairingRequired") {
                        statusView.text = "Pairing vereist: voer de PIN van de Mac in"
                        showPairingDialog()
                    } else {
                        statusView.text = "Fout ($code): $message"
                    }
                }
            }

            override fun onBitrate(bitrateKbps: Int) {
                runOnUiThread {
                    if (gen != sessionGeneration) return@runOnUiThread
                    ovBitrateKbps = bitrateKbps.toDouble()
                }
            }

            override fun onHostStats(message: JSONObject) {
                // Host stats are informational; client-side measurements drive the overlay.
            }

            override fun onClipboardData(text: String) {
                runOnUiThread {
                    val cm = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                    cm.setPrimaryClip(ClipData.newPlainText("Fluent Display", text))
                    Toast.makeText(this@MainActivity, "Clipboard van Mac ontvangen", Toast.LENGTH_SHORT).show()
                }
            }

            override fun onDisconnected(reason: String) {
                runOnUiThread {
                    if (gen != sessionGeneration) return@runOnUiThread
                    statusView.text = "Verbinding verbroken: $reason"
                    scheduleReconnect()
                }
            }
        }
        val client = ControlClient(
            host = effectiveHost,
            port = effectivePort,
            udpPort = udpPort,
            network = lanNetwork,
            clientName = "Android ${Build.MODEL}",
            clientId = clientId,
            token = prefs.getString("pairingToken", "") ?: "",
            pairingPin = pendingPairingPin,
            videoTransport = if (usbMode) "tcp" else "udp",
            onVideoPacket = { bytes -> newRtp.feedPacket(bytes) },
            defaults = defaults,
            metricsProvider = { feedbackMetrics },
            listener = listener
        )
        control = client
        client.start()
    }

    private fun scheduleReconnect() {
        if (userDisconnected) return
        val delay = minOf(5000L, 500L * (1L shl minOf(reconnectAttempts, 4)))
        reconnectAttempts++
        stopSession(sendStop = false)
        // Immediately clear the frozen last frame instead of leaving it on screen.
        recreateSurfaceView()
        statusView.visibility = View.VISIBLE
        discoveredView.visibility = View.VISIBLE
        handler.removeCallbacks(reconnectRunnable)
        handler.postDelayed(reconnectRunnable, delay)
        connectButton.text = "Connect"
    }

    private fun stopSession(sendStop: Boolean) {
        sessionGeneration++
        releaseWifiLock()
        val c = control
        control = null
        try {
            c?.stop(sendStop)
        } catch (_: Exception) {
        }
        try {
            rtp?.stop()
        } catch (_: Exception) {
        }
        rtp = null
        try {
            decoder?.stop()
        } catch (_: Exception) {
        }
        decoder = null
        depacketizer = null
        connected = false
        connecting = false
        handler.removeCallbacks(reconnectRunnable)
        handler.removeCallbacks(autoConnectRunnable)
    }

    private fun requestKeyframeThrottled() {
        val now = System.nanoTime()
        if (now - lastKeyframeRequestNanos < 250_000_000L) return
        lastKeyframeRequestNanos = now
        try {
            control?.requestKeyframe()
        } catch (_: Exception) {
        }
    }

    private fun updateMetrics() {
        val dep = depacketizer ?: return
        val dec = decoder ?: return
        val dNow = dep.snapshot()
        val cNow = dec.snapshot()
        val now = System.nanoTime()
        val dt = maxOf(0.0001, (now - lastSampleNanos) / 1_000_000_000.0)
        val dPackets = (dNow.packets - lastDepStats.packets).coerceAtLeast(0)
        val dLost = (dNow.lost - lastDepStats.lost).coerceAtLeast(0)
        val dFrames = (dNow.frames - lastDepStats.frames).coerceAtLeast(0)
        val dBytes = (dNow.bytes - lastDepStats.bytes).coerceAtLeast(0)
        val dDecoded = (cNow.decodedFrames - lastDecoderSnapshot.decodedFrames).coerceAtLeast(0)
        lastDepStats = dNow
        lastDecoderSnapshot = cNow
        lastSampleNanos = now

        val loss = if (dPackets + dLost > 0) 100.0 * dLost / (dPackets + dLost) else 0.0
        feedbackMetrics = ControlClient.ClientMetrics(
            lossPercent = loss,
            jitterMs = dNow.jitterMs,
            fps = dFrames / dt,
            decodedFps = dDecoded / dt,
            droppedFrames = cNow.droppedFrames.toInt(),
            queueLatencyMs = cNow.queueLatencyMs,
            decoderLoadPercent = 0.0
        )
        ovFps = dFrames / dt
        ovDecodeFps = dDecoded / dt
        ovBitrateKbps = dBytes * 8.0 / 1000.0 / dt
        ovLoss = loss
        ovJitter = dNow.jitterMs
        ovDropped = cNow.droppedFrames.toInt()
        ovDecodeMs = cNow.decodeMs
        ovRenderMs = cNow.renderMs
        ovQueueMs = cNow.queueLatencyMs
        ovE2eMs = cNow.inputToPhotonMs
        ovDecoder = cNow.codecName
        ovRtt = control?.rttMs ?: 0.0

        // If the control channel works but no UDP packets arrive on the LAN path (for example when
        // Tailscale/VPN intercepts only the TCP connection), fall back to the host's Tailscale IP
        // advertised in the mDNS TXT record.
        if (connected && dNow.packets == 0L && streamingSinceNanos > 0L &&
            (now - streamingSinceNanos) > 2_500_000_000L && !triedTailscaleFallback &&
            fallbackTailscaleHost.isNotEmpty() && currentHost != fallbackTailscaleHost
        ) {
            triedTailscaleFallback = true
            statusView.text = "Geen LAN-video (VPN actief?) — verbinden via Tailscale $fallbackTailscaleHost…"
            connectTo(fallbackTailscaleHost, currentPort)
        }
    }

    /** Returns the active Wi-Fi/Ethernet network (not the VPN) so sockets bypass Tailscale/VPN. */
    private fun activeLanNetwork(): Network? {
        return try {
            val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
            var chosen: Network? = null
            for (net in cm.allNetworks) {
                val caps = cm.getNetworkCapabilities(net) ?: continue
                val isLan = caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) || caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)
                val notVpn = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                android.util.Log.i("FluentDisplayNet", "network=$net lan=$isLan notVpn=$notVpn")
                if (isLan && notVpn && chosen == null) chosen = net
            }
            chosen
        } catch (e: Exception) {
            android.util.Log.w("FluentDisplayNet", "activeLanNetwork failed: ${e.message}")
            null
        }
    }

    private fun connectionType(): String {
        val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        val caps = cm.getNetworkCapabilities(cm.activeNetwork) ?: return "Onbekend"
        return when {
            caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) -> "Ethernet"
            caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) -> "WiFi"
            caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN) -> "VPN"
            else -> "Netwerk"
        }
    }

    private fun buildOverlayText(): String {
        return String.format(
            Locale.US,
            "FLUENT DISPLAY\n" +
                "Host: %s (%s)\n" +
                "Connection: %s\n" +
                "Resolution: %dx%d\n" +
                "Refresh rate: %d Hz\n" +
                "Stream FPS: %.1f\n" +
                "Decode FPS: %.1f\n" +
                "Codec: %s\n" +
                "Bitrate: %.2f Mbps\n\n" +
                "Decode: %.2f ms\n" +
                "Render: %.2f ms\n" +
                "Queue: %.2f ms\n" +
                "Input-to-photon (est.): %.2f ms\n\n" +
                "Packet loss: %.2f%%\n" +
                "Jitter: %.2f ms\n" +
                "Dropped frames: %d\n" +
                "Network RTT: %.1f ms\n" +
                "Decoder: %s",
            ovHostName, currentHost,
            connectionType(),
            ovWidth, ovHeight,
            ovFpsTarget,
            ovFps,
            ovDecodeFps,
            ovCodec,
            ovBitrateKbps / 1000.0,
            ovDecodeMs,
            ovRenderMs,
            ovQueueMs,
            ovE2eMs,
            ovLoss,
            ovJitter,
            ovDropped,
            ovRtt,
            ovDecoder
        )
    }

    override fun onPause() {
        super.onPause()
        // Keep streaming while the activity is visible; stop when the activity is destroyed or the user disconnects.
    }

    override fun onDestroy() {
        userDisconnected = true
        handler.removeCallbacksAndMessages(null)
        try {
            discovery?.stop()
        } catch (_: Exception) {
        }
        stopSession(sendStop = true)
        super.onDestroy()
    }
}
