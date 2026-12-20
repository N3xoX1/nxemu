package org.nxemu.ui.main

import android.app.Activity
import android.content.ContentResolver
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.util.Log
import android.widget.Toast
import org.nxemu.ui.emulation.EmulationActivity
import org.nxemu.utils.Translation.tr

// Public entry point for frontends (Cocoon, ES-DE, Daijisho...). It runs in its own short-lived task, hands the game
// to MainActivity with REORDER_TO_FRONT (so the request always reaches it, even under a running game) and finishes.
class GameLaunchActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val request = GameLaunchRequest.from(intent)
        if (request == null) {
            Log.w(TAG, "Rejected launch intent: ${intent.action} ${intent.data}")
            Toast.makeText(this, tr("This game can't be opened."), Toast.LENGTH_LONG).show()
        } else {
            request.keepPersistableAccess(this, intent)
            startActivity(
                request.toIntent(Intent(this, MainActivity::class.java))
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_REORDER_TO_FRONT)
            )
        }
        finish()
    }

    private companion object {
        const val TAG = "NxEmu-Launch"
    }
}

data class GameLaunchRequest(val path: String, val programId: Long) {
    // Carries the path as data too, so the read grant the frontend gave follows the game to the next activity.
    fun toIntent(target: Intent): Intent = target.apply {
        action = ACTION_LAUNCH_GAME
        putExtra(EmulationActivity.EXTRA_GAME_PATH, path)
        putExtra(EmulationActivity.EXTRA_PROGRAM_ID, programId)
        if (path.startsWith(CONTENT_PREFIX)) {
            data = Uri.parse(path)
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
    }

    fun keepPersistableAccess(activity: Activity, intent: Intent) {
        if (!path.startsWith(CONTENT_PREFIX) || intent.flags and Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION == 0) {
            return
        }
        try {
            activity.contentResolver.takePersistableUriPermission(Uri.parse(path), Intent.FLAG_GRANT_READ_URI_PERMISSION)
        } catch (_: SecurityException) {
            // A temporary grant is enough for this session.
        }
    }

    companion object {
        const val ACTION_LAUNCH_GAME = "org.nxemu.action.LAUNCH_GAME"
        private const val ACTION_TECH_DISCOVERED = "android.nfc.action.TECH_DISCOVERED"
        private const val CONTENT_PREFIX = "content://"

        // Accepts ACTION_VIEW and the Yuzu/Eden TECH_DISCOVERED action with a content:// or file:// data URI, or
        // EXTRA_GAME_PATH holding a content:// URI or an absolute path. Everything else is rejected.
        fun from(intent: Intent?): GameLaunchRequest? {
            if (intent == null || intent.flags and Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY != 0) {
                return null
            }
            val action = intent.action
            val fromData = if (action == Intent.ACTION_VIEW || action == ACTION_TECH_DISCOVERED || action == ACTION_LAUNCH_GAME) {
                pathFromUri(intent.data)
            } else {
                null
            }
            val path = fromData ?: pathFromExtra(intent.getStringExtra(EmulationActivity.EXTRA_GAME_PATH)) ?: return null
            return GameLaunchRequest(path, intent.getLongExtra(EmulationActivity.EXTRA_PROGRAM_ID, 0L))
        }

        private fun pathFromUri(uri: Uri?): String? = when (uri?.scheme) {
            ContentResolver.SCHEME_CONTENT -> uri.toString()
            ContentResolver.SCHEME_FILE -> uri.path?.takeIf { it.startsWith("/") }
            else -> null
        }

        private fun pathFromExtra(value: String?): String? = when {
            value.isNullOrEmpty() -> null
            value.startsWith(CONTENT_PREFIX) -> value
            value.startsWith("/") -> value
            value.startsWith("file://") -> pathFromUri(Uri.parse(value))
            else -> null
        }
    }
}
