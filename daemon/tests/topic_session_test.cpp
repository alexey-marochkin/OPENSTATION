#include "assistant/topic_session.hpp"

#include <cassert>

using namespace openstation;

// Запоздавший ответ не должен восстановить содержимое после очистки, отключения или смены профиля.
int main() {
    TopicSession memory;
    const std::string first = "Общий", second = "Другой";
    const std::string question = "Планируем поездку в Сочи летом. Что посмотреть?";
    const std::string answer = "Для поездки в Сочи подходит Имеретинская набережная.";
    TopicTurn turn;
    memory.start({}, first, false);
    assert(memory.select(first, question, turn).empty() && turn.question.empty());
    memory.finish(turn, answer);
    assert(!memory.status().count);
    memory.configure(first, true);
    assert(memory.select(first, question, turn).empty() && !turn.question.empty());
    memory.finish(turn, answer);
    assert(memory.status().count == 1 && memory.status().active);
    memory.end();
    assert(!memory.status().active);
    assert(memory.select(first, question, turn).find("Имеретинск") != std::string::npos);
    memory.configure(second, true);
    memory.finish(turn, answer);
    assert(!memory.status().count);
    assert(memory.select(first, question, turn).empty() && turn.question.empty());
    assert(memory.select(second, question, turn).empty());
    memory.configure(second, false);
    memory.configure(second, true);
    memory.finish(turn, answer);
    assert(!memory.status().count);
    memory.configure(first, true);
    assert(!memory.select(first, question, turn).empty());
    assert(memory.clear());
    memory.finish(turn, answer);
    assert(memory.status().count == 0 && !memory.status().active);
    assert(memory.clear());
    memory.configure("Анна М", true);
    memory.select("Анна М", question, turn);
    memory.finish(turn, answer);
    assert(memory.status().count == 1);
    memory.configure("Анна  М", true);
    assert(!memory.status().count);
    assert(memory.select("Анна  М", question, turn).empty());
    memory.configure("Анна М", true);
    assert(memory.status().count == 1);
    return 0;
}
