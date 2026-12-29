#pragma once

#include "assistant/topic_memory.hpp"
#include <cstdint>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace openstation {

// Одна незавершённая реплика на сетевой сессии. Прерванный ответ не попадает в сводку.
struct TopicTurn {
    std::string question;
    uint64_t generation = 0;
    bool switched = false;
};

// Связывает память профиля с жизненным циклом сессии. Блокировки конфигурации и
// захвата звука при чтении или записи хранилища не нужны.
class TopicSession {
public:
    // Загрузка локального хранилища один раз при старте службы, до открытия микрофона.
    void start(const std::string& path, const std::string& listener, bool enabled) {
        auto memory = std::make_unique<TopicMemory>(path);
        if (memory->expire(std::time(nullptr)) && !path.empty()) memory->save();
        std::lock_guard<std::mutex> lock(mu_);
        memory_ = std::move(memory);
        listener_ = listener;
        enabled_ = enabled;
        ++generation_;
    }

    // Смена профиля или согласия инвалидирует в том числе ответ, уже ожидаемый от модели.
    void configure(const std::string& listener, bool enabled) {
        std::lock_guard<std::mutex> lock(mu_);
        if (listener == listener_ && enabled == enabled_) return;
        if (memory_) memory_->end_session();
        listener_ = listener;
        enabled_ = enabled;
        ++generation_;
    }

    // Выбор выполняется по финальному вводу до создания ответа, не по частичным ASR-дельтам.
    std::string select(const std::string& listener, const std::string& question, TopicTurn& turn) {
        turn = {};
        std::lock_guard<std::mutex> lock(mu_);
        if (!enabled_ || !memory_ || listener != listener_ || question.empty()) return {};
        auto selection = memory_->select(listener, question, std::time(nullptr));
        if (selection.ignored) return {};
        turn = {selection.topic_id ? question : std::string(), ++generation_, selection.switched};
        // История текущей беседы остаётся у провайдера; при смене темы явно отделяем
        // её от подгруженной сводки, в том числе при переходе на совершенно новую тему.
        std::string context;
        if (selection.switched)
            context = "\nТема разговора изменилась. Не переноси факты и поручения предыдущей темы в новый вопрос.\n";
        if (!selection.summary.empty()) context += "\n" + selection.summary;
        return context;
    }

    // Удалённая во время выполнения инструмента сводка не попадёт в его следующий раунд.
    bool expired(const TopicTurn& turn) const {
        if (!turn.generation) return false;
        std::lock_guard<std::mutex> lock(mu_);
        return !enabled_ || turn.generation != generation_;
    }

    // Один ответ можно учесть не более одного раза, даже при повторной доставке TurnDone.
    void finish(TopicTurn& turn, const std::string& reply) {
        if (turn.question.empty()) return;
        std::lock_guard<std::mutex> lock(mu_);
        if (memory_ && enabled_ && turn.generation == generation_ && !reply.empty()) {
            memory_->remember(listener_, turn.question, reply, std::time(nullptr));
        }
        turn = {};
    }

    // После завершения беседы новую тему определяет новое обращение, не последняя реплика.
    void end() {
        std::lock_guard<std::mutex> lock(mu_);
        if (memory_) memory_->end_session();
        ++generation_;
    }

    // Пустой аргумент означает только текущий профиль. Заметки пользователя не затрагиваются.
    bool clear(const std::string& listener = {}) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!memory_) return false;
        if (listener.empty() || listener == listener_) ++generation_;
        return memory_->clear(listener.empty() ? listener_ : listener);
    }

    struct Status { bool enabled; size_t count; bool active; };

    // Во внешний статус не выводим названия тем, вопросы и выдержки.
    Status status() const {
        std::lock_guard<std::mutex> lock(mu_);
        return {enabled_, memory_ ? memory_->size(listener_, std::time(nullptr)) : 0,
                enabled_ && memory_ && memory_->active()};
    }

private:
    mutable std::mutex mu_;
    std::unique_ptr<TopicMemory> memory_;
    std::string listener_;
    bool enabled_ = false;
    uint64_t generation_ = 0;
};

} // namespace openstation
