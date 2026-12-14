package org.nxemu.ui.emulation

import android.annotation.SuppressLint
import android.os.Bundle
import android.view.KeyEvent
import android.webkit.JavascriptInterface
import android.webkit.MimeTypeMap
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.webkit.WebViewAssetLoader
import androidx.webkit.WebViewCompat
import androidx.webkit.WebViewFeature
import org.nxemu.R
import org.nxemu.utils.ThemeHelper
import org.nxemu.utils.WebPages
import java.io.File

/** Shows a web page stored in the game, such as its manual: other apps cannot read the files it is extracted to. */
class OfflinePageActivity : ComponentActivity() {
    private lateinit var webView: WebView

    private val footerButtons = mapOf(
        KeyEvent.KEYCODE_BUTTON_A to "A",
        KeyEvent.KEYCODE_BUTTON_B to "B",
        KeyEvent.KEYCODE_BUTTON_X to "X",
        KeyEvent.KEYCODE_BUTTON_Y to "Y",
        KeyEvent.KEYCODE_BUTTON_L1 to "L",
        KeyEvent.KEYCODE_BUTTON_R1 to "R",
    )

    @SuppressLint("SetJavaScriptEnabled")
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val page = intent.data
        val folder = intent.getStringExtra(EXTRA_PAGE_FOLDER)
        if (page == null || folder == null) {
            finish()
            return
        }
        val pageFiles = WebViewAssetLoader.Builder().addPathHandler("/", GamePageFiles(File(folder))).build()
        webView = WebView(this).apply {
            defaultFocusHighlightEnabled = false
            settings.allowFileAccess = false
            settings.allowContentAccess = false
            settings.javaScriptEnabled = true
            settings.blockNetworkLoads = true
            settings.useWideViewPort = true
            settings.loadWithOverviewMode = true
            webViewClient = object : WebViewClient() {
                override fun shouldInterceptRequest(view: WebView, request: WebResourceRequest): WebResourceResponse? =
                    pageFiles.shouldInterceptRequest(request.url)

                override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest): Boolean {
                    if (request.url.scheme == page.scheme && request.url.authority == page.authority) {
                        return false
                    }
                    WebPages.openInBrowser(this@OfflinePageActivity, request.url)
                    return true
                }
            }
        }
        addConsoleBrowserApi()
        setContentView(FrameLayout(this).apply {
            fitsSystemWindows = true
            addView(webView)
        })
        ThemeHelper.hideSystemBars(this)
        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                pressFooterButton("B", androidBack = true)
            }
        })
        webView.loadUrl(page.toString())
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            ThemeHelper.hideSystemBars(this)
        }
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        val button = footerButtons[event.keyCode] ?: return super.dispatchKeyEvent(event)
        if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
            pressFooterButton(button)
        }
        return true
    }

    override fun onDestroy() {
        if (::webView.isInitialized) {
            webView.destroy()
        }
        super.onDestroy()
    }

    /** The pages call the `window.nx` object of the console's browser: without it their scripts stop. */
    private fun addConsoleBrowserApi() {
        if (!WebViewFeature.isFeatureSupported(WebViewFeature.DOCUMENT_START_SCRIPT)) {
            return
        }
        webView.addJavascriptInterface(PageBridge(), "NxEmuPage")
        val script = resources.openRawResource(R.raw.window_nx).bufferedReader().use { it.readText() }
        WebViewCompat.addDocumentStartJavaScript(webView, script, setOf(PAGE_ORIGIN))
    }

    // A page can silence a button, as on the console, but Android's Back must always lead out.
    private fun pressFooterButton(button: String, androidBack: Boolean = false) {
        webView.evaluateJavascript("window.nxemuPressFooterButton !== undefined ? nxemuPressFooterButton('$button') : 'default'") { outcome ->
            val silenced = outcome == "\"unassigned\""
            if (outcome != "\"done\"" && (!silenced || androidBack)) {
                pressConsoleDefault(button)
            }
        }
    }

    private fun pressConsoleDefault(button: String) {
        when (button) {
            "A" -> pressEnter()
            "B" -> if (webView.canGoBack()) webView.goBack() else finish()
            "X" -> finish()
        }
    }

    private fun pressEnter() {
        webView.dispatchKeyEvent(KeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_ENTER))
        webView.dispatchKeyEvent(KeyEvent(KeyEvent.ACTION_UP, KeyEvent.KEYCODE_ENTER))
    }

    private inner class PageBridge {
        @JavascriptInterface
        fun endApplet() {
            runOnUiThread { finish() }
        }
    }

    companion object {
        const val EXTRA_PAGE_FOLDER = "org.nxemu.PAGE_FOLDER"
        const val PAGE_ORIGIN = "https://" + WebViewAssetLoader.DEFAULT_DOMAIN
    }
}

/** Serves the files of one game's pages and nothing else, so a page cannot read other files of the device. */
private class GamePageFiles(folder: File) : WebViewAssetLoader.PathHandler {
    private val folder = folder.canonicalFile

    override fun handle(path: String): WebResourceResponse {
        val file = File(folder, path).canonicalFile
        if (!file.startsWith(folder) || !file.isFile) {
            return WebResourceResponse(null, null, 404, "Not Found", null, null)
        }
        return WebResourceResponse(mimeType(file), null, file.inputStream())
    }

    // Scripts and styles are refused unless served with their own type.
    private fun mimeType(file: File): String {
        val extension = file.extension.lowercase()
        return when (extension) {
            "htm", "html" -> "text/html"
            "js" -> "text/javascript"
            "css" -> "text/css"
            else -> MimeTypeMap.getSingleton().getMimeTypeFromExtension(extension) ?: "application/octet-stream"
        }
    }
}
