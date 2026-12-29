package com.openstation.launcher

import org.json.JSONArray
import org.json.JSONObject
import org.junit.Assert.*
import org.junit.Test

class ChildMusicPolicyTest {
    private val first = YmTrack("1", "1", "Первая", "Группа", "", "", "", 1000)
    private val adult = first.copy(id = "2", realId = "20", explicit = true)
    private val last = first.copy(id = "3", realId = "3", title = "Последняя")
    private val mixed = listOf(first, adult, last)

    // Все формы пометок преобразуются в один признак даже после сериализации состояния ТВ.
    @Test fun explicitMetadataSurvivesApiAndSnapshot() {
        val marks = listOf(
            JSONObject().put("contentWarning", " ExPLiCit "), JSONObject().put("contentWarning", "18+"),
            JSONObject().put("explicit", true), JSONObject().put("explicit", 1),
            JSONObject().put("ageRestriction", 18), JSONObject().put("ageRestriction", "21+"),
            JSONObject().put("title", "Композиция (18+)"), JSONObject().put("version", "18+"),
            JSONObject().put("album", JSONObject().put("explicit", true)),
            JSONObject().put("playlist", JSONObject().put("ageRestriction", 18)),
            JSONObject().put("albums", JSONArray().put(JSONObject()).put(JSONObject().put("contentWarning", "explicit")))
        )
        for (raw in marks) {
            val track = YmTrack.fromApiJson(raw.put("id", 7))!!
            assertTrue(raw.toString(), track.explicit)
            val snapshot = YmPlayerSnapshot(currentTrack = track, queuePreview = listOf(track)).toJson()
            val restored = YmPlayerSnapshot.fromJson(JSONObject(snapshot.toString()))
            assertTrue(restored.currentTrack!!.explicit)
            assertTrue(restored.queuePreview.single().explicit)
            snapshot.remove("currentTrack")
            assertTrue(YmPlayerSnapshot.fromJson(snapshot).currentTrack!!.explicit)
        }
    }

    // Не блокируем музыку без пометки и безосновательно не повышаем возрастное ограничение.
    @Test fun lowerRatingsAndUnmarkedTracksStayAvailable() {
        val raw = JSONObject().put("id", 5).put("ageRestriction", "16+").put("contentWarning", "clean")
            .put("explicit", false).put("title", "2018+ год").put("genre", "rap")
        assertTrue(ChildMusicPolicy.allowed(YmTrack.fromApiJson(raw)!!))
        assertTrue(ChildMusicPolicy.allowed(YmTrack.fromApiJson(JSONObject().put("id", 1))!!))
        assertFalse(ChildMusicPolicy.allowed(first.copy(restored = true)))
        assertFalse(ChildMusicPolicy.allowed(first.copy(localPath = "локальный файл")))
    }

    // Пометка плейлиста и пометка оболочки Rotor важнее вложенного explicit=false.
    @Test fun enclosingWarningsCannotBeClearedByNestedMetadata() {
        for (parent in listOf(false, true)) {
            val item = JSONObject().put("explicit", !parent).put("track", JSONObject().put("id", 2).put("explicit", false))
            val track = YmTrack.fromApiJson(ChildMusicPolicy.unwrap(item, "track"))!!.withExplicit(parent)
            assertTrue(track.explicit)
            assertTrue(track.copy(liked = true).withExplicit(false).explicit)
        }
    }

    // Смешанную подборку очищаем, но единственный запрос песни нельзя подменять соседней выдачей.
    @Test fun onlyCollectionsAndArtistRequestsMaySkipBlockedSearchResult() {
        assertTrue(ChildMusicPolicy.fixedSearch("Первая", false, ""))
        assertTrue(ChildMusicPolicy.fixedSearch("Группа Первая", false, "Группа"))
        assertTrue(ChildMusicPolicy.fixedSearch("Плейлист", true, ""))
        assertFalse(ChildMusicPolicy.fixedSearch("плейлист Утро", false, ""))
        assertFalse(ChildMusicPolicy.fixedSearch("альбом Утро", false, ""))
        assertFalse(ChildMusicPolicy.fixedSearch("Группа", false, "Группа"))
    }

    // Фильтрация подборки не меняет исходный список; явный выбор не заменяется соседним треком.
    @Test fun pinnedAndUnpinnedSelectionsHaveDifferentRules() {
        assertEquals(listOf(first, last) to 1, ChildMusicPolicy.select(mixed, 2, fixed = true))
        assertEquals(listOf(last) to 0, ChildMusicPolicy.select(mixed.drop(1), 0, fixed = false))
        assertThrows(ChildMusicPolicy.Blocked::class.java) { ChildMusicPolicy.select(mixed, 1, fixed = true) }
        assertThrows(ChildMusicPolicy.Blocked::class.java) { ChildMusicPolicy.select(listOf(adult), 0, fixed = false) }
        assertEquals(listOf(first, adult, last), mixed)
    }

    // Удалённый API элемент, realId и идентификатор с альбомом не должны сдвинуть выбранную песню.
    @Test fun exactPlayHonoursTheOriginalTarget() {
        val ids = listOf("77", "2:55", "3")
        assertEquals(1, ChildMusicPolicy.exactIndex(mixed, 1, "", ids))
        assertEquals(1, ChildMusicPolicy.exactIndex(mixed, 0, "20", ids))
        assertEquals(2, ChildMusicPolicy.exactIndex(mixed, 2, "", emptyList()))
        val missing = ChildMusicPolicy.exactIndex(mixed, 0, "", ids)
        assertThrows(IllegalArgumentException::class.java) { ChildMusicPolicy.select(mixed, missing, fixed = true) }
        assertThrows(IllegalArgumentException::class.java) { ChildMusicPolicy.exactIndex(mixed, 3, "", ids) }
    }

    // Возобновление остановленной взрослой записи блокируется; переключение и повтор ищут разрешённые.
    @Test fun transportChecksPreviousQueueAndRepeat() {
        for (op in listOf("play", "play_pause", "prev")) {
            val index = ChildMusicPolicy.transportIndex(op, mixed, 1, 5000, false)
            assertThrows(ChildMusicPolicy.Blocked::class.java) { ChildMusicPolicy.select(mixed, index, fixed = true) }
        }
        assertEquals(2, ChildMusicPolicy.transportIndex("next", mixed, 0, 0, false))
        assertEquals(0, ChildMusicPolicy.transportIndex("prev", mixed, 2, 0, false))
        assertEquals(0, ChildMusicPolicy.transportIndex("next", mixed, 2, 0, true))
        assertEquals(-1, ChildMusicPolicy.transportIndex("next", listOf(adult), 0, 0, true))
    }

    // Один ответ сети проверяем в двух режимах: не переносим фильтр на новый взрослый запуск.
    @Test fun refillAndShuffleCannotReintroduceExplicitTracks() {
        val queue = listOf(first)
        val safe = YandexMusicPlayer.newWaveTracks(queue, 0, mixed, child = true)
        assertEquals(listOf(last), safe)
        assertEquals(listOf(adult, last), YandexMusicPlayer.newWaveTracks(queue, 0, mixed))
        val (shuffled, _) = YandexMusicPlayer.shuffleQueuePreservingAnchor(queue + safe, 1)
        val (restored, index) = YandexMusicPlayer.restoreQueuePreservingTrack(queue + safe, shuffled, last.id)
        assertEquals(listOf(first, last), restored)
        assertEquals(1, index)
    }

    // Все восемь команд идут через защищённую отправку; неизвестная команда ничего не запускает.
    @Test fun dispatchUsesOnlySupportedOperations() {
        val commands = listOf("play_query", "play_my_wave", "play_liked", "play_exact", "play", "next", "prev", "play_pause")
        val calls = mutableListOf<String>()
        for (op in commands + listOf("", "play_chart", "play_local", "child_play")) {
            val result = ChildMusicPolicy.dispatch(JSONObject().put("operation", op)) { calls.add(it) }
            assertEquals(op in commands, result.getBoolean("ok"))
        }
        assertEquals(commands, calls)
    }

    // На входе RPC и после получения каталога код отказа одинаков, декодер не запускается.
    @Test fun explicitBlockedResponseIsConsistent() {
        for (marked in listOf(false, true)) {
            val req = JSONObject().put("operation", "play_exact").put("explicit", marked)
            var checked = false
            val response = ChildMusicPolicy.dispatch(req) {
                checked = true
                ChildMusicPolicy.select(mixed, 1, fixed = true)
                fail("Запрещённая запись попала в плеер")
            }
            assertEquals(!marked, checked)
            assertFalse(response.getBoolean("ok"))
            assertEquals("explicit_blocked", response.getString("errorCode"))
            assertTrue(response.getString("error").contains("18+"))
        }
    }

    // Между проверкой и ответом каталога могли прийти стоп, новый запрос или истечь 13 секунд.
    @Test fun cancelledAndLateSelectionsNeverCommit() {
        val request = ChildMusicPolicy.Request(100)
        request.checkActive(request, 101)
        assertThrows(IllegalStateException::class.java) { request.accept(null, 102) }
        assertThrows(IllegalStateException::class.java) { request.accept(ChildMusicPolicy.Request(103), 104) }
        assertThrows(IllegalStateException::class.java) { request.accept(request, 13100) }
        assertFalse(request.accepted)
        val fresh = ChildMusicPolicy.Request(13101)
        fresh.accept(fresh, 13102)
        assertTrue(fresh.accepted)
        assertThrows(IllegalStateException::class.java) { fresh.accept(fresh, 13103) }
    }
}
