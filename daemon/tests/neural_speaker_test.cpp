#include "assistant/neural_speaker.hpp"
#include "assistant/speaker_classifier.hpp"
#include "assistant/child_music.hpp"
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <cmath>

using namespace openstation;
using namespace std::chrono_literals;

// Контрольный вызов не обращается к сети. Старый лаунчер должен ответить отказом, а не запустить трек.
static void check_music() {
    assert(likely_child({SpeakerCategory::Child,290,0.9f,24,1}));
    assert(!likely_child({SpeakerCategory::Child,290,0.3f,4,1}));
    assert(!likely_child({SpeakerCategory::Female,215,0.9f,24,1}));
    SpeakerClassifier detector;
    SpeakerPcm sample(12000);
    for (size_t i=0; i<sample.size(); ++i) sample[i] = static_cast<int16_t>(4000*std::sin(6.283185307*305*i/16000));
    detector.observe(sample.data(), sample.size(), 12, 1000);
    assert(likely_child(detector.snapshot()));
    int calls = 0;
    auto old_launcher = [&](const json::Value& msg) {
        ++calls;
        assert(music::str(msg,"action") == "child_play");
        return music::error("unsupported", "unknown action");
    };
    for (auto text : {R"({"explicit":true})",R"({"album":{"contentWarning":"EXPLICIT"}})",
                      R"({"albums":[{"ageRestriction":18}]})",R"json({"query":"Запись (18+)"})json"}) {
        json::Value v;
        assert(json::Parser::parse(text, v));
        auto result = child_music::play(v,"play_query","yandex",old_launcher);
        assert(!music::success(result) && music::str(result,"code")=="explicit_blocked" && calls==0);
    }
    auto args = json::Value::make_obj();
    assert(!music::success(child_music::play(args,"play","spotify",old_launcher)) && !calls);
    auto error = child_music::play(args,"play_exact","yandex",old_launcher);
    assert(calls == 1 && !music::success(error) && !music::allow_external_transport(error,"",nullptr));
    auto result = child_music::play(args,"next","yandex",[](const json::Value& msg){
        assert(music::str(msg,"operation")=="next" && music::str(msg,"action")=="child_play");
        auto ok=json::Value::make_obj(); ok["ok"]=json::Value::make_bool(true); return ok;
    });
    assert(music::success(result) && music::field(result,"handled").as_bool());
}

// Тесты профилей и конкурирующей отмены не требуют наличия модели в CI.
static void check_profiles() {
    VoiceVector a(512), b(512); a[0]=1; b[1]=1;
    VoiceKeys keys{{"A",a},{"B",b}};
    assert(identify_voice(keys,a)=="A" && identify_voice(keys,b)=="B");
    keys["C"]=a;
    assert(identify_voice(keys,a).empty() && identify_voice(keys,{}).empty());
    SpeakerModel model;
    assert(!model.load("/not/a/voice/model", "") && !model.ready());
    NeuralSpeaker stream(model);
    assert(!stream.start(a,{},{}));
    VoiceEnrollment enrollment;
    assert(!enrollment.begin("Общий",0) && !enrollment.begin("A",1));
    const uint64_t ticket = enrollment.begin("A",0);
    assert(ticket && !enrollment.begin("A",0));
    std::thread cancel([&]{enrollment.cancel();});
    assert(enrollment.finish(model,ticket).status==409);
    cancel.join();
    assert(!enrollment.recording() && !enrollment.samples("A"));
    assert(enrollment.begin("B",0));
    assert(enrollment.finish(model,ticket).status==409 && enrollment.recording());
    enrollment.cancel();
}

// Необязательный стенд: директорий с PCM 16 кГц, имена N-M.pcm (диктор и номер реплики).
static SpeakerPcm clip(const std::string& base, int person, int phrase) {
    std::ifstream input(base+"/"+std::to_string(person)+"-"+std::to_string(phrase)+".pcm",std::ios::binary);
    assert(input);
    SpeakerPcm x(64000);
    input.read(reinterpret_cast<char*>(x.data()),x.size()*sizeof(int16_t));
    x.resize(static_cast<size_t>(input.gcount())/sizeof(int16_t));
    assert(x.size()>=3200);
    return x;
}

// Передаём окно небольшими блоками и забираем решение только после завершения фонового расчёта.
static bool accepted(NeuralSpeaker& speaker, const SpeakerPcm& pcm, bool vad) {
    speaker.reset_segment();
    SpeakerPcm silence(320);
    bool passed=false;
    for (size_t off=0;off+320<=pcm.size() && off<12800;off+=320)
        passed |= !speaker.feed(pcm.data()+off,320,true,true,vad).empty();
    auto deadline=std::chrono::steady_clock::now()+3s;
    while (speaker.pending() && std::chrono::steady_clock::now()<deadline) {
        passed |= !speaker.feed(silence.data(),320,false,true,false).empty();
        std::this_thread::sleep_for(2ms);
    }
    assert(!speaker.pending());
    return passed;
}

// Регистрация трёх разных фраз, выбор по имени, проверка естественного перебивания и отрицательных пар.
static void real_model(const char* path, const char* libs, const char* samples) {
    SpeakerModel model;
    assert(path && libs && samples && model.load(path,libs));
    VoiceEnrollment enrollment;
    VoiceKeys keys;
    for (int i=0;i<5;++i) {
        auto name=std::to_string(i);
        for (int j=0;j<3;++j) {
            auto pcm=clip(samples,i,j); pcm.resize(64000);
            const auto ticket = enrollment.begin(name,j);
            assert(ticket && enrollment.capture(pcm.data(),pcm.size()));
            auto result=enrollment.finish(model,ticket);
            assert(result.status==200 && result.count==j+1);
            if (j==2) {
                assert(enrollment.consume(result.ticket) && !enrollment.consume(result.ticket));
                keys[name]=result.key;
            }
        }
    }
    int identified=0, same=0, rejected=0, repeats=0;
    NeuralSpeaker speaker(model);
    for (int i=0;i<5;++i) {
        auto wake=model.extract(clip(samples,i,3),200);
        const auto who=identify_voice(keys,wake);
        assert(who.empty() || who==std::to_string(i));
        if (!who.empty()) ++identified;
        assert(speaker.start(wake,keys,who));
        assert(!accepted(speaker,clip(samples,i,4),false));
        for (int j=0;j<5;++j) {
            const bool match=speaker.matches(clip(samples,j,8));
            if (i==j) repeats+=match; else assert(!match);
            for (int k : {4,5,6}) {
                const bool pass=accepted(speaker,clip(samples,j,k),true);
                if (i==j) same+=pass; else rejected+=!pass;
            }
        }
        speaker.reset();
        assert(!speaker.active() && !speaker.pending());
    }
    std::printf("CAM++ profiles=%d/5 repeats=%d/5 accepted=%d/15 rejected=%d/60\n",identified,repeats,same,rejected);
    std::fflush(stdout);
    assert(identified>=4 && repeats>=4 && same>=12 && rejected>=57);
}

int main() {
    check_music(); check_profiles();
    if (const char* path=std::getenv("OS_TEST_SPEAKER_MODEL"))
        real_model(path,std::getenv("OS_TEST_SPEAKER_LIBS"),std::getenv("OS_TEST_SPEAKER_PCM"));
}
