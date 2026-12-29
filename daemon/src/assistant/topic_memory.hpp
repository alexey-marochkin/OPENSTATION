#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace openstation {

// Ограничения объёма, глубины стека и срока жизни локальной тематической памяти.
struct TopicMemoryLimits {
    // Максимум независимых профилей слушателей в хранилище.
    size_t max_listeners = 16;
    // Максимум тем в стеке одного профиля слушателя.
    size_t max_topics_per_listener = 12;
    // Максимум компактных фактов внутри одной темы.
    size_t max_facts_per_topic = 8;
    // Максимум байт UTF-8 на один сохранённый факт.
    size_t max_fact_bytes = 240;
    // Максимум байт UTF-8 на данные одной темы (ключевые основы и факты).
    size_t max_topic_bytes = 2048;
    // Максимум байт UTF-8 на все темы одного профиля слушателя.
    size_t max_listener_bytes = 16 * 1024;
    // Максимум байт UTF-8 на все профили в хранилище.
    size_t max_total_bytes = 64 * 1024;
    // Предельный размер файла памяти, допустимый при чтении с диска.
    size_t max_file_bytes = 256 * 1024;
    // Время жизни темы без обращений в секундах (по умолчанию 7 суток).
    int64_t ttl_sec = 7 * 24 * 3600;
};

// Результат выбора темы по текущему пользовательскому запросу.
struct TopicSelection {
    // Безопасная цитируемая сводка текущей темы как данные (без текущего вопроса).
    std::string summary;
    // Неприватный устойчивый идентификатор выбранной темы (0, если тема не активна).
    uint64_t topic_id = 0;
    // Признак смены активной темы внутри сессии для сброса истории провайдера.
    bool switched = false;
    // Признак возврата к ранее сохранённой теме из стека профиля.
    bool resumed = false;
    // Признак служебной или неинформативной реплики без подмешивания контекста.
    bool ignored = false;
};

// Локальная переносимая тематическая память с изоляцией по профилям слушателей,
// вытеснением по MRU/байтам/TTL и фильтрацией чувствительных данных.
class TopicMemory {
public:
    // Создаёт хранилище по указанному пути файла (пустой путь — только RAM)
    // и при наличии файла сразу загружает сохранённое состояние с диска.
    explicit TopicMemory(std::string path = {}, TopicMemoryLimits limits = {});

    // Выбирает или удерживает активную тему для профиля listener по запросу user_text
    // в момент времени now_sec без выполнения файлового ввода-вывода.
    TopicSelection select(const std::string& listener,
                          const std::string& user_text,
                          int64_t now_sec);

    // Сохраняет компактный полезный факт по паре user_text/reply в активную или
    // определённую тему профиля listener и атомарно записывает файл при изменении.
    bool remember(const std::string& listener,
                  const std::string& user_text,
                  const std::string& reply,
                  int64_t now_sec);

    // Завершает текущий диалоговый сеанс и очищает временный активный контекст,
    // сохраняя накопленные темы профилей.
    void end_session();

    // Идемпотентно очищает темы указанного профиля listener, не затрагивая другие
    // профили; возвращает false только при ошибке сохранения файла.
    bool clear(const std::string& listener);

    // Удаляет просроченные темы во всех профилях. Вызывается вне обработки микрофона.
    bool expire(int64_t now_sec);

    // Возвращает число сохранённых (непросроченных на now_sec) тем профиля listener
    // без изменения состояния и без обращений к диску.
    size_t size(const std::string& listener, int64_t now_sec = 0) const;

    // Возвращает true, если в текущем сеансе выбрана активная тема.
    bool active() const;

    // Загружает состояние с диска с проверкой лимитов, формата и секретов;
    // отсутствие файла считается чистым стартом и возвращает true.
    bool load(int64_t now_sec = 0);

    // Атомарно сохраняет состояние на диск с правами 0600 через временный файл.
    bool save() const;

private:
    // Компактная запись темы в MRU-стеке профиля.
    struct TopicEntry {
        // Неприватный числовой идентификатор темы.
        uint64_t id = 0;
        // Метка времени создания темы (секунды).
        int64_t created_at = 0;
        // Метка последнего обращения к теме (секунды).
        int64_t updated_at = 0;
        // Первичные безопасные ключевые основы из запросов пользователя.
        std::vector<std::string> primary_keys;
        // Вторичные безопасные ключевые основы из уточнений и кратких итогов.
        std::vector<std::string> secondary_keys;
        // Компактные проверенные факты без сырых логов и команд.
        std::vector<std::string> facts;
    };

    // Стек недавно использованных тем (индекс 0 — самая свежая тема) одного профиля.
    struct ListenerBucket {
        // Упорядоченный по свежести список тем профиля.
        std::vector<TopicEntry> topics;
    };

    // Нормализует имя профиля слушателя (пустое сводится к "Общий").
    static std::string normalize_listener(const std::string& raw);

    // Проверяет, просрочена ли тема относительно времени now_sec.
    bool is_expired(const TopicEntry& topic, int64_t now_sec) const;

    // Вычисляет оценочный объём темы в байтах для контроля лимитов.
    static size_t topic_bytes(const TopicEntry& topic);

    // Вычисляет суммарный объём всех тем профиля в байтах.
    static size_t bucket_bytes(const ListenerBucket& bucket);

    // Вычисляет суммарный объём всех профилей хранилища в байтах.
    size_t total_bytes() const;

    // Удаляет просроченные темы указанного профиля и при необходимости сбрасывает активную.
    void purge_expired(const std::string& norm_listener, int64_t now_sec);

    // Ищет тему по идентификатору в стеке профиля и возвращает её индекс или npos.
    static size_t find_topic_index(const ListenerBucket& bucket, uint64_t topic_id);

    // Поднимает тему с индексом idx на вершину MRU-стека профиля.
    static void promote_topic(ListenerBucket& bucket, size_t idx);

    // Формирует безопасную цитируемую сводку фактов темы без текущего вопроса.
    static std::string format_summary(const TopicEntry& topic);

    // Обрезает факты и вторичные ключи одной темы по лимитам числа записей и байт.
    void trim_topic(TopicEntry& topic) const;

    // Обновляет время обращения активной темы и заполняет её сводку в out.
    bool fill_active_summary(const std::string& norm_listener,
                             int64_t now_sec,
                             TopicSelection& out);

    // Обеспечивает соблюдение лимитов фактов, байт темы, тем профиля и общего объёма.
    void enforce_limits(const std::string& protected_listener, uint64_t protected_topic_id);

    // Добавляет факт в тему с дедупликацией и соблюдением лимитов фактов.
    void upsert_fact(TopicEntry& topic, const std::string& fact);

    // Дополняет первичные и вторичные безопасные ключевые основы темы.
    static void merge_keywords(TopicEntry& topic,
                               const std::vector<std::string>& primary,
                               const std::vector<std::string>& secondary);

    // Находит лучшую тему в стеке профиля по ключевым основам запроса; возвращает индекс или npos.
    size_t match_topic_in_bucket(const ListenerBucket& bucket,
                                 const std::vector<std::string>& query_keys,
                                 uint64_t active_id,
                                 bool explicit_return,
                                 bool allow_active_bias,
                                 bool force_new_topic) const;

    // Путь к локальному JSON-файлу памяти (пустой — режим только в RAM).
    std::string path_;
    // Действующие ограничения по количеству, байтам и TTL.
    TopicMemoryLimits limits_;
    // Хранилище стеков тем по нормализованным именам профилей слушателей.
    std::map<std::string, ListenerBucket> listeners_;
    // Монотонный счётчик неприватных идентификаторов тем.
    uint64_t next_topic_id_ = 1;
    // Нормализованное имя профиля активной сессии.
    std::string active_listener_;
    // Идентификатор активной темы текущей сессии (0 — нет активной темы).
    uint64_t active_topic_id_ = 0;
    // Временная пустая тема текущей сессии до первого сохранённого факта.
    bool has_pending_topic_ = false;
    // Содержимое временной пустой темы (удаляется при end_session без записи на диск).
    TopicEntry pending_topic_;
};

} // namespace openstation
