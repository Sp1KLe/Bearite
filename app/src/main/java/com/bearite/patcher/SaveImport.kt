package com.bearite.patcher

import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import android.widget.Toast
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import android.content.ContentValues
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import java.io.File
import java.io.FileOutputStream
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * Загрузка сохранения .sba с телефона: файл выбирается в проводнике и кладётся в папку сохранений игры.
 * Игра работает внутри лаунчера, поэтому её данные лежат в папках лаунчера (внутренней и в Android/data/.../files).
 * Игра читает сохранение только под СВОИМ именем и из СВОЕЙ папки, поэтому файл не просто кладётся рядом:
 * если настоящий файл игры уже есть (в любой из двух папок), его содержимое заменяется; если ещё нет, файл пишется во внутреннюю папку лаунчера (там игра хранит свои .sba). Служебный migration-marker.sba не трогается.
 */
class SaveImport(private val act: AppCompatActivity) {

    companion object {
        /** Сначала видимая в проводнике Android/data/…/files, потом внутренняя папка лаунчера. */
        private fun rootsOf(ctx: Context): List<File> = listOfNotNull(ctx.getExternalFilesDir(null), ctx.filesDir).distinctBy { it.absolutePath }

        /** Служебные файлы игры с расширением .sba (например, маркер миграции на 28 байт): это не сохранения, их нельзя трогать. */
        private fun isSave(f: File) = f.name.endsWith(".sba", ignoreCase = true) && !f.name.equals("migration-marker.sba", ignoreCase = true)

        private fun walk(dir: File, depth: Int, out: MutableList<File>, all: Boolean) {
            if (depth > 5 || out.size > 400) return
            val kids = try { dir.listFiles() } catch (_: Throwable) { null } ?: return
            for (f in kids) {
                if (f.isDirectory) { if (f.name != "maps" && f.name != "cache") walk(f, depth + 1, out, all) }
                else if (all || isSave(f)) out.add(f)
            }
        }

        /**
         * Файл .sba, положенный вручную через проводник в Android/data/…/files, игра не увидит, если её настоящее сохранение лежит
         * во внутренней папке лаунчера. Перед запуском игры такой файл (если он новее) переносится на место настоящего.
         */
        fun syncDropped(ctx: Context) {
            try {
                val ext = ctx.getExternalFilesDir(null) ?: return
                val int = ctx.filesDir
                if (ext.absolutePath == int.absolutePath) return
                val dropped = ext.listFiles { f -> f.isFile && isSave(f) } ?: return
                if (dropped.isEmpty()) return
                val inner = ArrayList<File>(); walk(int, 0, inner, false)
                for (f in dropped) {
                    val twin = inner.firstOrNull { it.name.equals(f.name, ignoreCase = true) } ?: File(int, f.name)
                    if (f.length() == 0L) continue
                    if (twin.exists() && f.lastModified() <= twin.lastModified()) continue
                    val data = f.readBytes()
                    if (twin.exists() && twin.readBytes().contentEquals(data)) continue
                    twin.writeBytes(data)
                    BLog.i("сохранение: файл из проводника ${f.absolutePath} перенесён на место ${twin.absolutePath}, ${data.size} байт")
                }
            } catch (t: Throwable) { BLog.e("сохранение: перенос файла из проводника не удался", t) }
        }
    }

    private fun roots(): List<File> = rootsOf(act)

    private fun existing(): List<File> { val l = ArrayList<File>(); for (r in roots()) walk(r, 0, l, false); return l }

    /** Пишет в лог, что лежит в папках игры: по этому видно, куда игра кладёт сохранения. */
    fun logLayout() {
        for (r in roots()) {
            val l = ArrayList<File>(); walk(r, 0, l, true)
            BLog.i("сохранения: папка ${r.absolutePath}, файлов ${l.size}: " + l.take(40).joinToString("; ") { it.relativeTo(r).path + " (" + it.length() + ")" })
        }
    }

    /** Диагностика: где игра на самом деле держит сохранения. Пишет в лог все файлы данных лаунчера (внутренние и Android/data), кроме кэшей и текстур. */
    fun logDataLayout() {
        val skip = setOf("cache", "code_cache", "texturepacks", "scene_tex", "lib", "no_backup", "app_webview", "mods")
        val out = ArrayList<String>()
        fun go(dir: File, base: File, depth: Int) {
            if (depth > 6 || out.size >= 150) return
            val kids = try { dir.listFiles() } catch (_: Throwable) { null } ?: return
            for (f in kids.sortedBy { it.name }) {
                if (f.isDirectory) { if (f.name !in skip) go(f, base, depth + 1) }
                else out.add(f.relativeTo(base).path + " (" + f.length() + ", " + SimpleDateFormat("dd.MM HH:mm", Locale.US).format(Date(f.lastModified())) + ")")
            }
        }
        val bases = listOfNotNull(File(act.applicationInfo.dataDir), act.getExternalFilesDir(null)).distinctBy { it.absolutePath }
        for (b in bases) {
            out.clear(); go(b, b, 0)
            BLog.i("файлы данных [${b.absolutePath}] (${out.size}): " + out.joinToString("; "))
        }
    }

    private fun nameOf(uri: Uri): String {
        try {
            act.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                if (c.moveToFirst()) return c.getString(0) ?: ""
            }
        } catch (_: Throwable) {}
        return uri.lastPathSegment?.substringAfterLast('/') ?: "save.sba"
    }

    fun handle(uri: Uri) {
        val name = nameOf(uri)
        val data = try {
            act.contentResolver.openInputStream(uri)?.use { it.readBytes() }
        } catch (t: Throwable) { BLog.e("сохранение: не прочитал файл", t); null }
        if (data == null || data.isEmpty()) { toast("Не получилось прочитать файл"); return }
        if (data.size > 30_000_000) { toast("Файл слишком большой для сохранения"); return }
        BLog.i("сохранение: выбран «$name», ${data.size} байт")
        logLayout()
        if (!name.endsWith(".sba", ignoreCase = true)) {
            AlertDialog.Builder(act).setTitle("Это не .sba").setMessage("Файл «$name» не похож на сохранение .sba. Всё равно загрузить?")
                .setNegativeButton("Отмена", null).setPositiveButton("Загрузить") { _, _ -> choose(name, data) }.show()
        } else choose(name, data)
    }

    /**
     * Куда писать: 1) настоящие файлы игры с тем же именем (в обеих папках); 2) иначе самый свежий настоящий файл игры
     * (игра читает его только под своим именем); 3) иначе файла ещё нет: пишем под именем выбранного файла в обе папки.
     */
    private fun choose(name: String, data: ByteArray) {
        val safe = name.replace(Regex("[\\\\/:*?\"<>|]"), "_").ifBlank { "save.sba" }
        val have = existing().sortedByDescending { it.lastModified() }
        val same = have.filter { it.name.equals(safe, ignoreCase = true) }
        val replacing = have.isNotEmpty()
        val targets = when {
            same.isNotEmpty() -> same
            have.isNotEmpty() -> listOf(have.first())
            else -> listOf(File(act.filesDir, safe))   // игра держит свои .sba во внутренней папке (там же лежит её migration-marker.sba)
        }
        try {
            for (t in targets) {
                t.parentFile?.mkdirs()
                t.writeBytes(data)
                if (t.length() != data.size.toLong()) throw java.io.IOException("размер записанного файла не совпал: ${t.name}")
                BLog.i("сохранение: записано ${t.absolutePath}, ${data.size} байт (${if (replacing) "заменён файл игры" else "файла игры ещё не было"})")
            }
            val msg = buildString {
                append(if (replacing) "Сохранение игры заменено:" else "Файл записан (в игре ещё не было сохранения):").append("\n")
                append(targets.joinToString("\n") { it.absolutePath })
                if (!replacing) append("\n\nЕсли игра не увидит файл, запусти её, создай любое сохранение, выйди и загрузи файл ещё раз: он встанет под настоящее имя.")
                else append("\n\nЗапусти игру и открой слот сохранения.")
            }
            AlertDialog.Builder(act).setTitle("Сохранение загружено").setMessage(msg).setPositiveButton("Ок", null).show()
        } catch (t: Throwable) {
            BLog.e("сохранение: не записалось", t)
            toast("Не получилось записать: ${t.message}")
        }
    }

    /** Настоящие файлы сохранений игры: они лежат во внутренней папке лаунчера, в проводнике их не видно. */
    private fun gameSaves(): List<File> = existing().sortedBy { it.name }

    /** Копия файла в «Загрузки» под именем с датой. Возвращает, куда легло. */
    private fun copyToDownloads(f: File, stamp: String): String {
        val name = "${f.nameWithoutExtension}-$stamp.sba"
        if (Build.VERSION.SDK_INT >= 29) {
            val v = ContentValues().apply {
                put(MediaStore.Downloads.DISPLAY_NAME, name)
                put(MediaStore.Downloads.MIME_TYPE, "application/octet-stream")
                put(MediaStore.Downloads.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS)
            }
            val u = act.contentResolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, v) ?: throw java.io.IOException("не удалось создать файл в «Загрузки»")
            (act.contentResolver.openOutputStream(u) ?: throw java.io.IOException("не удалось записать файл")).use { o -> f.inputStream().use { it.copyTo(o) } }
        } else {
            val d = File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), name)
            d.parentFile?.mkdirs()
            FileOutputStream(d).use { o -> f.inputStream().use { it.copyTo(o) } }
        }
        return "Загрузки/$name"
    }

    /** Кнопка «Сохранения игры»: показать настоящие файлы, скопировать их в «Загрузки» или удалить (с копией). */
    fun manage() {
        val files = gameSaves()
        if (files.isEmpty()) {
            AlertDialog.Builder(act).setTitle("Сохранения игры").setMessage("Файлов сохранения пока нет: игра создаст их при первом сохранении.").setPositiveButton("Ок", null).show()
            return
        }
        val list = files.joinToString("\n") { "• ${it.name} (${it.length() / 1024} КБ)" }
        AlertDialog.Builder(act).setTitle("Сохранения игры")
            .setMessage("Игра хранит их внутри лаунчера, в проводнике их не видно:\n$list")
            .setNeutralButton("Скопировать в Загрузки") { _, _ ->
                try {
                    val stamp = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date())
                    val where = files.map { copyToDownloads(it, stamp) }
                    AlertDialog.Builder(act).setTitle("Скопировано").setMessage(where.joinToString("\n")).setPositiveButton("Ок", null).show()
                } catch (t: Throwable) { BLog.e("сохранение: копия не удалась", t); toast("Не получилось скопировать: ${t.message}") }
            }
            .setNegativeButton("Удалить") { _, _ ->
                AlertDialog.Builder(act).setTitle("Удалить сохранения?")
                    .setMessage("Копия уйдёт в «Загрузки», потом файлы будут удалены. Игра начнёт с чистого листа.")
                    .setNegativeButton("Отмена", null)
                    .setPositiveButton("Удалить") { _, _ ->
                        try {
                            val stamp = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date())
                            for (f in files) copyToDownloads(f, stamp)   // сначала копия: если не вышла, ничего не удаляем
                            var n = 0
                            for (f in files) if (f.delete()) n++
                            BLog.i("сохранение: удалено файлов $n из ${files.size}, копии в Загрузках ($stamp)")
                            toast("Удалено файлов: $n. Копия в «Загрузки».")
                        } catch (t: Throwable) { BLog.e("сохранение: удаление не удалось", t); toast("Не удалили (копия не вышла): ${t.message}") }
                    }.show()
            }
            .setPositiveButton("Закрыть", null).show()
    }

    private fun toast(s: String) = Toast.makeText(act, s, Toast.LENGTH_LONG).show()
}
