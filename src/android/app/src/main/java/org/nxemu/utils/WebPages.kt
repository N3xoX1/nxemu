package org.nxemu.utils

import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.widget.Toast
import org.nxemu.ui.emulation.OfflinePageActivity
import org.nxemu.utils.Translation.tr
import java.io.File

/** Opens the pages games ask for. */
object WebPages {
    fun openInBrowser(context: Context, url: Uri) {
        // Only web addresses leave the emulator: never another app's scheme a game could name.
        if (url.scheme != "https" && url.scheme != "http") {
            return
        }
        try {
            context.startActivity(Intent(Intent.ACTION_VIEW, url).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
        } catch (_: ActivityNotFoundException) {
            Toast.makeText(context, tr("No app is available to open %1", url.toString()), Toast.LENGTH_LONG).show()
        }
    }

    fun openOfflinePage(context: Context, file: File, pageArguments: String) {
        val folder = gamePagesFolder(file) ?: return
        val page = Uri.parse(OfflinePageActivity.PAGE_ORIGIN).buildUpon()
        file.relativeTo(folder).invariantSeparatorsPath.split('/').forEach { name -> page.appendPath(name) }
        page.encodedQuery(pageArguments.ifEmpty { null })
        context.startActivity(
            Intent(context, OfflinePageActivity::class.java)
                .setData(page.build())
                .putExtra(OfflinePageActivity.EXTRA_PAGE_FOLDER, folder.path)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        )
    }

    // The core extracts each game's pages to cache/offline_web_applet_<kind>/<title id>.
    private fun gamePagesFolder(file: File): File? =
        generateSequence(file.parentFile) { folder -> folder.parentFile }
            .firstOrNull { folder -> folder.parentFile?.name?.startsWith("offline_web_applet_") == true }
}
