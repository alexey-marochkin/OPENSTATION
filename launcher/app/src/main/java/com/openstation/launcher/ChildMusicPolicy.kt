package com.openstation.launcher

import org.json.JSONObject

/** Ограничения относятся к запрошенной очереди, а не к аккаунту или настройке телевизора. */
internal object ChildMusicPolicy {
    private val operations = setOf("play_query", "play_my_wave", "play_liked", "play_exact", "play", "next", "prev", "play_pause")
    private val adultLabel = Regex("""(?<![\p{L}\d])18\s*\+(?!\d)""")

    class Blocked : Exception("Музыка с отметкой 18+ недоступна для детского голоса")

    /** Отсчёт начинается с получения пакета, включая ожидание в обеих очередях исполнителей. */
    class Request(receivedAtMs: Long) {
        val deadlineMs = receivedAtMs + 13_000L
        var accepted = false
            private set

        // Вызывается под блокировкой плеера перед передачей ему проверенной очереди.
        fun checkActive(current: Request?, nowMs: Long) {
            check(current === this && !accepted && nowMs < deadlineMs) { "Запрос воспроизведения отменён или устарел" }
        }

        // Либо плеер принял команду, либо тайм-аут её отменил. Оба решения принимаются под одним lock.
        fun accept(current: Request?, nowMs: Long) {
            checkActive(current, nowMs)
            accepted = true
        }
    }

    // Учитываем только явные пометки, без предположений о жанре или исполнителе.
    private fun marked(obj: JSONObject?): Boolean {
        if (obj == null) return false
        val warning = obj.optString("contentWarning").trim()
        val age = obj.optString("ageRestriction").trim().removeSuffix("+").trim().toDoubleOrNull()
        return obj.optBoolean("explicit") || obj.optString("explicit").trim() == "1" ||
            warning.equals("explicit", true) || warning == "18+" || (age != null && age >= 18) ||
            adultLabel.containsMatchIn(obj.optString("title")) || adultLabel.containsMatchIn(obj.optString("version"))
    }

    // В выдаче Музыки один трек может принадлежать нескольким альбомам.
    fun explicit(obj: JSONObject?): Boolean {
        if (obj == null) return false
        if (marked(obj) || marked(obj.optJSONObject("album")) || marked(obj.optJSONObject("playlist"))) return true
        val albums = obj.optJSONArray("albums") ?: return false
        return (0 until albums.length()).any { marked(albums.optJSONObject(it)) }
    }

    // При снятии оболочки элемента не теряем предупреждение самой оболочки.
    fun unwrap(item: JSONObject, key: String): JSONObject {
        val inner = item.optJSONObject(key) ?: item
        if (inner !== item && explicit(item)) inner.put("explicit", true)
        return inner
    }

    // У восстановленного сторонним модулем аудио и локальных файлов нет проверенной маркировки Яндекс Музыки.
    fun allowed(track: YmTrack): Boolean = !track.explicit && !track.restored && track.localPath == null

    // Проверяем конкретную песню до фильтрации, чтобы не подставить соседнюю вместо запрещённой.
    fun select(tracks: List<YmTrack>, index: Int, fixed: Boolean): Pair<List<YmTrack>, Int> {
        val target = tracks.getOrNull(index) ?: throw IllegalArgumentException("Запрошенный трек не найден")
        val safe = tracks.filter(::allowed)
        if ((fixed && !allowed(target)) || safe.isEmpty()) {
            if (target.explicit || (!fixed && tracks.any { it.explicit })) throw Blocked()
            throw IllegalArgumentException("Для детского голоса доступна только музыка из каталога Яндекса")
        }
        return safe to if (fixed) tracks.subList(0, index).count(::allowed) else 0
    }

    // Соседние результаты допустимы только для запроса подборки или исполнителя, а не названия песни.
    fun fixedSearch(query: String, single: Boolean, artist: String): Boolean {
        if (single) return true
        val words = YandexMusicSearchPolicy.tokenize(query)
        if (words.any { it in setOf("альбом", "album", "плейлист", "playlist", "подборку", "подборка") }) return false
        return artist.isBlank() || YandexMusicSearchPolicy.cleanQueryTokens(query) != YandexMusicSearchPolicy.cleanQueryTokens(artist)
    }

    // Сверяемся с исходными ID: API может не вернуть часть очереди или поменять порядок треков.
    fun exactIndex(tracks: List<YmTrack>, startIndex: Int, startTrackId: String, requestedIds: List<String>): Int {
        val target = startTrackId.trim().ifBlank {
            if (requestedIds.isEmpty()) return startIndex
            requestedIds.distinct().getOrNull(startIndex) ?: throw IllegalArgumentException("Запрошенный трек не найден")
        }.substringBefore(':')
        return tracks.indexOfFirst { it.id == target || it.stableId == target }
    }

    // Учитываем обычное поведение «назад»: после 4,5 с заново запускается текущая запись.
    fun transportIndex(operation: String, tracks: List<YmTrack>, current: Int, positionMs: Long, repeatAll: Boolean): Int {
        if (current !in tracks.indices) return -1
        return when (operation) {
            "next" -> (current + 1 until tracks.size).firstOrNull { allowed(tracks[it]) }
                ?: if (repeatAll) tracks.indexOfFirst(::allowed) else -1
            "prev" -> if (positionMs > 4500L) current else (current - 1 downTo 0).firstOrNull { allowed(tracks[it]) } ?: current
            else -> current
        }
    }

    // Отказ не передаётся старым обработчикам: они проигрывают треки без фильтра.
    fun dispatch(request: JSONObject, play: (String) -> Unit): JSONObject {
        val operation = request.optString("operation")
        if (operation !in operations) return JSONObject().put("ok", false).put("error", "Неизвестная детская команда музыки")
        return try {
            if (explicit(request) || explicit(request.optJSONObject("track")) ||
                adultLabel.containsMatchIn(request.optString("trackTitle"))) throw Blocked()
            play(operation)
            JSONObject().put("ok", true)
        } catch (e: Blocked) {
            JSONObject().put("ok", false).put("error", e.message).put("errorCode", "explicit_blocked")
        }
    }
}
