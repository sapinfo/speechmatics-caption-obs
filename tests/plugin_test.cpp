/*
 * 플러그인 통합 시험 — 실제 libobs + 로컬 가짜 Speechmatics 서버
 *
 * OBS 화면, API 키, 인터넷 없이 플러그인 소스를 그대로 돌린다. 텍스트 소스는 받은 문자열을
 * 기록하는 가짜로 바꿔 화면에 나갈 자막을 검사한다. 시험 하나가 프로세스 하나라서 크래시도
 * 그 시험의 실패로 잡힌다.
 *
 *   plugin_test <시험 이름>   (이름 없이 실행하면 목록 출력)
 */
#include <obs.h>
#include <obs-module.h>
#include <util/platform.h>

#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocketServer.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using json = nlohmann::json;
using namespace std::chrono_literals;

// 플러그인이 접속할 주소 (SPEECHMATICS_RT_URL 매크로가 이 함수를 부른다)
static int g_port = 0;
const char *test_rt_url()
{
	static std::string url;
	url = "ws://127.0.0.1:" + std::to_string(g_port) + "/v2";
	return url.c_str();
}

#define CHECK(cond)                                                                    \
	do {                                                                           \
		if (!(cond)) {                                                         \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			dump_state();                                                  \
			_exit(1);                                                      \
		}                                                                      \
	} while (0)

static void dump_state();

static bool wait_for(const std::function<bool()> &fn, std::chrono::milliseconds timeout = 3000ms)
{
	auto end = std::chrono::steady_clock::now() + timeout;
	while (std::chrono::steady_clock::now() < end) {
		if (fn())
			return true;
		std::this_thread::sleep_for(10ms);
	}
	return fn();
}

// ─── 가짜 텍스트 소스: 받은 문자열을 기록 ───
static std::mutex g_text_mutex;
static std::map<std::string, std::vector<std::string>> g_texts;

static const std::string ORIG = "speechmatics_text";
static const std::string TRANS = "speechmatics_text_trans";

static void record_text(void *data, obs_data_t *settings)
{
	std::lock_guard<std::mutex> lock(g_text_mutex);
	g_texts[*static_cast<std::string *>(data)].push_back(obs_data_get_string(settings, "text"));
}

static void *fake_text_create(obs_data_t *settings, obs_source_t *source)
{
	auto *name = new std::string(obs_source_get_name(source));
	record_text(name, settings);
	return name;
}

static std::string shown(const std::string &which)
{
	std::lock_guard<std::mutex> lock(g_text_mutex);
	auto &v = g_texts[which];
	return v.empty() ? "" : v.back();
}

static bool ever_shown(const std::string &which, const std::string &text)
{
	std::lock_guard<std::mutex> lock(g_text_mutex);
	for (const auto &t : g_texts[which])
		if (t == text)
			return true;
	return false;
}

static void dump_state()
{
	std::lock_guard<std::mutex> lock(g_text_mutex);
	for (const auto &kv : g_texts) {
		fprintf(stderr, "  %s:\n", kv.first.c_str());
		size_t from = kv.second.size() > 5 ? kv.second.size() - 5 : 0;
		for (size_t i = from; i < kv.second.size(); i++)
			fprintf(stderr, "    [%zu] \"%s\"\n", i, kv.second[i].c_str());
	}
}

// ─── 가짜 Speechmatics 서버 ───
struct mock_server {
	std::unique_ptr<ix::WebSocketServer> server;
	std::mutex mutex;
	std::vector<json> starts; // StartRecognition 메시지들
	std::vector<json> others; // 그 밖의 JSON 메시지들
	std::map<ix::WebSocket *, int> audio_count;
	std::atomic<int> opens{0};
	std::atomic<int> pings{0};
	std::atomic<int64_t> audio_bytes{0};
	ix::WebSocket *current{nullptr};

	// 동작 설정
	json language_pack;
	json reject;            // 비어 있지 않으면 StartRecognition에 이 Error로 답하고 닫음
	int reject_code{0};
	std::atomic<int> reject_times{0};
	json warning; // RecognitionStarted 뒤에 보낼 Warning

	void start()
	{
		server = std::make_unique<ix::WebSocketServer>(g_port, "127.0.0.1");
		server->disablePerMessageDeflate();
		server->setOnClientMessageCallback([this](std::shared_ptr<ix::ConnectionState>, ix::WebSocket &ws,
							  const ix::WebSocketMessagePtr &msg) { on_message(ws, msg); });
		CHECK(server->listenAndStart());
	}

	void on_message(ix::WebSocket &ws, const ix::WebSocketMessagePtr &msg)
	{
		if (msg->type == ix::WebSocketMessageType::Ping)
			pings++;
		if (msg->type == ix::WebSocketMessageType::Open) {
			std::lock_guard<std::mutex> lock(mutex);
			opens++;
			current = &ws;
		}
		if (msg->type == ix::WebSocketMessageType::Close) {
			std::lock_guard<std::mutex> lock(mutex);
			if (current == &ws)
				current = nullptr;
		}
		if (msg->type != ix::WebSocketMessageType::Message)
			return;

		if (msg->binary) {
			int seq;
			{
				std::lock_guard<std::mutex> lock(mutex);
				seq = ++audio_count[&ws];
			}
			audio_bytes += (int64_t)msg->str.size();
			ws.sendText(json{{"message", "AudioAdded"}, {"seq_no", seq}}.dump());
			return;
		}

		json m = json::parse(msg->str);
		std::string type = m.value("message", "");
		if (type == "StartRecognition") {
			{
				std::lock_guard<std::mutex> lock(mutex);
				starts.push_back(m);
				audio_count[&ws] = 0;
			}
			if (reject_times > 0) {
				reject_times--;
				ws.sendText(reject.dump());
				ws.close((uint16_t)reject_code, reject.value("type", ""));
				return;
			}
			json started = {{"message", "RecognitionStarted"}, {"id", "test"}};
			if (!language_pack.is_null())
				started["language_pack_info"] = language_pack;
			ws.sendText(started.dump());
			if (!warning.is_null())
				ws.sendText(warning.dump());
			return;
		}
		{
			std::lock_guard<std::mutex> lock(mutex);
			m["_audio_received"] = audio_count[&ws];
			others.push_back(m);
		}
		if (type == "EndOfStream")
			ws.sendText(json{{"message", "EndOfTranscript"}}.dump());
	}

	void send(const json &m)
	{
		std::lock_guard<std::mutex> lock(mutex);
		CHECK(current != nullptr);
		current->sendText(m.dump());
	}

	void close_client(int code, const std::string &reason)
	{
		std::lock_guard<std::mutex> lock(mutex);
		CHECK(current != nullptr);
		current->close((uint16_t)code, reason);
	}

	int count(const std::string &type)
	{
		std::lock_guard<std::mutex> lock(mutex);
		int n = 0;
		for (const auto &m : others)
			n += m.value("message", "") == type;
		return n;
	}

	json last(const std::string &type)
	{
		std::lock_guard<std::mutex> lock(mutex);
		for (auto it = others.rbegin(); it != others.rend(); ++it)
			if (it->value("message", "") == type)
				return *it;
		return {};
	}

	json last_start()
	{
		std::lock_guard<std::mutex> lock(mutex);
		return starts.empty() ? json() : starts.back();
	}
};

static mock_server g_server;

// ─── 메시지 만들기 ───
struct word {
	std::string content;
	std::string attaches{"none"};
};

static json transcript(const std::string &type, const std::vector<word> &words, double start, double end)
{
	json results = json::array();
	std::string text;
	for (const auto &w : words) {
		json r = {{"type", w.attaches == "none" ? "word" : "punctuation"},
			  {"start_time", start},
			  {"end_time", end},
			  {"alternatives", json::array({{{"content", w.content}, {"confidence", 1.0}}})}};
		if (w.attaches != "none")
			r["attaches_to"] = w.attaches;
		results.push_back(r);
		text += w.content + " ";
	}
	return {{"message", type},
		{"metadata", {{"start_time", start}, {"end_time", end}, {"transcript", text}}},
		{"results", results}};
}

static json translation(const std::string &type, const std::string &text, double start, double end)
{
	return {{"message", type},
		{"language", "en"},
		{"results", json::array({{{"content", text}, {"start_time", start}, {"end_time", end}}})}};
}

static json eou(double t)
{
	return {{"message", "EndOfUtterance"}, {"metadata", {{"start_time", t}, {"end_time", t}}}};
}

// ─── OBS 환경 ───
static obs_source_t *g_audio = nullptr;
static obs_source_t *g_plugin = nullptr;
static std::atomic<bool> g_pump_stop{false};
static std::thread g_pump;

static void pump_audio()
{
	std::vector<float> buf(960, 0.1f); // 48kHz 20ms
	auto next = std::chrono::steady_clock::now();
	while (!g_pump_stop) {
		obs_source_audio a = {};
		a.data[0] = a.data[1] = reinterpret_cast<const uint8_t *>(buf.data());
		a.frames = 960;
		a.speakers = SPEAKERS_STEREO;
		a.format = AUDIO_FORMAT_FLOAT_PLANAR;
		a.samples_per_sec = 48000;
		a.timestamp = os_gettime_ns();
		obs_source_output_audio(g_audio, &a);
		next += 20ms;
		std::this_thread::sleep_until(next);
	}
}

static void create_plugin(const json &overrides = json::object())
{
	json s = {{"api_key", "test-key"}, {"audio_source", "mic"}, {"language", "en"}};
	s.update(overrides);
	obs_data_t *settings = obs_data_create_from_json(s.dump().c_str());
	g_plugin = obs_source_create_private("speechmatics_caption", "captions", settings);
	obs_data_release(settings);
	CHECK(g_plugin != nullptr);
}

static void setup()
{
	ix::initNetSystem();
	g_port = 20000 + (int)(getpid() % 30000);
	CHECK(obs_startup("en-US", nullptr, nullptr));
	obs_audio_info oai = {};
	oai.samples_per_sec = 48000;
	oai.speakers = SPEAKERS_STEREO;
	CHECK(obs_reset_audio(&oai));

	static obs_source_info text = {};
	text.id = "text_ft2_source_v2";
	text.type = OBS_SOURCE_TYPE_INPUT;
	text.get_name = [](void *) { return "fake text"; };
	text.create = fake_text_create;
	text.destroy = [](void *d) { delete static_cast<std::string *>(d); };
	text.update = record_text;
	obs_register_source(&text);

	static obs_source_info mic = {};
	mic.id = "fake_mic";
	mic.type = OBS_SOURCE_TYPE_INPUT;
	mic.output_flags = OBS_SOURCE_AUDIO;
	mic.get_name = [](void *) { return "fake mic"; };
	mic.create = [](obs_data_t *, obs_source_t *src) -> void * { return src; };
	mic.destroy = [](void *) {};
	obs_register_source(&mic);

	CHECK(obs_module_load());
	g_audio = obs_source_create("fake_mic", "mic", nullptr, nullptr);
	CHECK(g_audio != nullptr);
	g_pump = std::thread(pump_audio);
}

static void destroy_plugin()
{
	obs_source_release(g_plugin);
	g_plugin = nullptr;
	obs_wait_for_destroy_queue();
}

static void teardown()
{
	if (g_plugin)
		destroy_plugin();
	std::this_thread::sleep_for(200ms); // 남은 오디오 콜백이 있으면 여기서 터진다
	g_pump_stop = true;
	g_pump.join();
	if (g_server.server)
		g_server.server->stop();
}

static std::string click(const char *button)
{
	obs_properties_t *props = obs_source_properties(g_plugin);
	obs_property_t *p = obs_properties_get(props, button);
	obs_property_button_clicked(p, g_plugin);
	std::string label = obs_property_description(p);
	obs_properties_destroy(props);
	return label;
}

static std::string button_label()
{
	obs_properties_t *props = obs_source_properties(g_plugin);
	std::string label = obs_property_description(obs_properties_get(props, "start_stop"));
	obs_properties_destroy(props);
	return label;
}

static void start_and_listen()
{
	click("start_stop");
	CHECK(wait_for([] { return shown(ORIG) == "Listening..."; }));
}

// ─── 시험들 ───

static void test_partial_follows_final_with_space()
{
	g_server.start();
	create_plugin();
	start_and_listen();
	g_server.send(transcript("AddTranscript", {{"hello"}}, 0, 1));
	g_server.send(transcript("AddPartialTranscript", {{"world"}}, 1, 2));
	CHECK(wait_for([] { return shown(ORIG) == "hello world"; }));
}

static void test_punctuation_final_attaches_to_previous()
{
	g_server.start();
	create_plugin();
	start_and_listen();
	g_server.send(transcript("AddTranscript", {{"hello"}, {"there"}}, 0, 1));
	g_server.send(transcript("AddTranscript", {{".", "previous"}}, 1, 1));
	CHECK(wait_for([] { return shown(ORIG) == "hello there."; }));
}

static void test_japanese_has_no_word_spaces()
{
	g_server.language_pack = {{"word_delimiter", ""}};
	g_server.start();
	create_plugin({{"language", "ja"}});
	start_and_listen();
	g_server.send(transcript("AddTranscript", {{"今日"}, {"は"}}, 0, 1));
	g_server.send(transcript("AddPartialTranscript", {{"晴れ"}, {"です"}}, 1, 2));
	CHECK(wait_for([] { return shown(ORIG) == "今日は晴れです"; }));
}

static void test_caption_holds_after_utterance_then_clears()
{
	g_server.start();
	create_plugin({{"caption_hold", 1.0}});
	start_and_listen();
	g_server.send(transcript("AddTranscript", {{"hello"}}, 0, 1));
	g_server.send(eou(1.5));
	std::this_thread::sleep_for(500ms);
	CHECK(shown(ORIG) == "hello");
	CHECK(wait_for([] { return shown(ORIG).empty(); }, 1500ms));
}

static void test_next_utterance_replaces_previous()
{
	g_server.start();
	create_plugin();
	start_and_listen();
	g_server.send(transcript("AddTranscript", {{"first"}}, 0, 1));
	g_server.send(eou(1.5));
	g_server.send(transcript("AddPartialTranscript", {{"second"}}, 2, 3));
	CHECK(wait_for([] { return shown(ORIG) == "second"; }));
}

static void test_late_translation_is_shown_and_not_mixed()
{
	g_server.start();
	create_plugin({{"display_mode", "both"}, {"language", "ko"}, {"target_lang", "en"}});
	start_and_listen();
	g_server.send(transcript("AddTranscript", {{"하나"}}, 0, 1));
	g_server.send(eou(1.5));
	g_server.send(transcript("AddTranscript", {{"둘"}}, 2, 3));
	// 첫 발화의 번역이 다음 발화가 시작된 뒤에 도착
	g_server.send(translation("AddTranslation", "One.", 0, 1));
	CHECK(wait_for([] { return shown(TRANS) == "One."; }));
	CHECK(shown(ORIG) == "둘");
	g_server.send(eou(3.5));
	g_server.send(translation("AddTranslation", "Two.", 2, 3));
	CHECK(wait_for([] { return shown(TRANS) == "Two."; }));
	CHECK(!ever_shown(TRANS, "One. Two."));
}

static void test_caption_length_is_bounded_without_utterance_end()
{
	g_server.start();
	create_plugin({{"eou_silence", 0.0}});
	start_and_listen();
	CHECK(!g_server.last_start()["transcription_config"].contains("conversation_config"));
	for (int i = 0; i < 200; i++)
		g_server.send(transcript("AddTranscript", {{"word" + std::to_string(i)}}, i, i + 1));
	CHECK(wait_for([] {
		std::string s = shown(ORIG);
		return s.size() > 7 && s.substr(s.size() - 7) == "word199";
	}));
	CHECK(shown(ORIG).size() <= 200);
	CHECK(shown(ORIG).substr(0, 4) == "word"); // 단어 중간에서 자르지 않음
}

static void test_reconnects_after_network_drop()
{
	g_server.start();
	create_plugin();
	start_and_listen();
	// 서버가 사라져 첫 재연결까지 실패한 뒤 돌아온다
	g_server.server->stop();
	g_server.server.reset();
	std::this_thread::sleep_for(5s);
	int before = g_server.opens;
	g_server.start();
	CHECK(wait_for([&] { return g_server.opens > before && shown(ORIG) == "Listening..."; }, 15s));
	int64_t bytes = g_server.audio_bytes;
	CHECK(wait_for([&] { return g_server.audio_bytes > bytes; }));
	CHECK(button_label() == "Stop Caption");
}

static void test_bad_key_stops_and_keeps_message()
{
	g_server.reject = {{"message", "Error"}, {"type", "not_authorised"}, {"reason", "Invalid key"}};
	g_server.reject_code = 4001;
	g_server.reject_times = 100;
	g_server.start();
	create_plugin();
	click("start_stop");
	CHECK(wait_for([] { return shown(ORIG) == "Error: Invalid key"; }));
	std::this_thread::sleep_for(7s);
	CHECK(g_server.opens == 1);
	CHECK(shown(ORIG) == "Error: Invalid key");
	CHECK(button_label() == "Start Caption");
}

static void test_busy_server_is_retried_with_delay()
{
	g_server.reject = {{"message", "Error"}, {"type", "quota_exceeded"}, {"reason", "Too many sessions"}};
	g_server.reject_code = 4005;
	g_server.reject_times = 1;
	g_server.start();
	create_plugin();
	click("start_stop");
	CHECK(wait_for([] { return g_server.opens == 1; }));
	std::this_thread::sleep_for(4s); // 문서: 최소 5초 뒤 재시도
	CHECK(g_server.opens == 1);
	CHECK(wait_for([] { return shown(ORIG) == "Listening..."; }, 8s));
	CHECK(g_server.opens == 2);
}

static void test_delete_after_error_does_not_crash()
{
	g_server.start();
	create_plugin();
	start_and_listen();
	g_server.send({{"message", "Error"}, {"type", "not_allowed"}, {"reason", "nope"}});
	CHECK(wait_for([] { return shown(ORIG) == "Error: nope"; }));
	destroy_plugin();
	std::this_thread::sleep_for(500ms);
}

static void test_restart_after_error_sends_audio_once()
{
	g_server.start();
	create_plugin();
	start_and_listen();
	g_server.send({{"message", "Error"}, {"type", "not_allowed"}, {"reason", "nope"}});
	CHECK(wait_for([] { return shown(ORIG) == "Error: nope"; }));
	click("start_stop");
	CHECK(wait_for([] { return shown(ORIG) == "Listening..."; }));
	std::this_thread::sleep_for(300ms);
	int64_t from = g_server.audio_bytes;
	std::this_thread::sleep_for(2s);
	double rate = (double)(g_server.audio_bytes - from) / 2.0;
	fprintf(stderr, "audio rate: %.0f bytes/s (expected 32000)\n", rate);
	CHECK(std::fabs(rate - 32000.0) < 6000.0);
}

static void test_test_button_shows_result()
{
	g_server.start();
	create_plugin();
	click("test_connection");
	CHECK(wait_for([] { return g_server.count("EndOfStream") == 1; }));
	std::this_thread::sleep_for(1s);
	CHECK(shown(ORIG).find("OK") != std::string::npos);
}

static void test_test_button_keeps_error()
{
	g_server.reject = {{"message", "Error"}, {"type", "not_authorised"}, {"reason", "Invalid key"}};
	g_server.reject_code = 4001;
	g_server.reject_times = 1;
	g_server.start();
	create_plugin();
	click("test_connection");
	CHECK(wait_for([] { return ever_shown(ORIG, "Error: Invalid key"); }));
	std::this_thread::sleep_for(1s);
	CHECK(shown(ORIG) == "Error: Invalid key");
}

static void test_test_button_during_captioning_is_ignored()
{
	g_server.start();
	create_plugin();
	start_and_listen();
	for (int i = 0; i < 3; i++)
		click("test_connection");
	int64_t from = g_server.audio_bytes;
	std::this_thread::sleep_for(1s);
	CHECK(g_server.audio_bytes > from + 16000);
	CHECK(g_server.opens == 1);
	CHECK(button_label() == "Stop Caption");
}

static void test_button_mashing_then_delete()
{
	g_server.start();
	create_plugin();
	for (int i = 0; i < 10; i++) {
		click("test_connection");
		std::this_thread::sleep_for(std::chrono::milliseconds(i * 5));
	}
	destroy_plugin();
	create_plugin();
	for (int i = 0; i < 9; i++) {
		click("start_stop");
		std::this_thread::sleep_for(std::chrono::milliseconds(i * 10));
	}
	destroy_plugin();
	std::this_thread::sleep_for(500ms);
}

static void test_end_of_stream_counts_sent_audio()
{
	g_server.start();
	create_plugin();
	start_and_listen();
	std::this_thread::sleep_for(1s);
	click("start_stop");
	CHECK(wait_for([] { return g_server.count("EndOfStream") == 1; }));
	json eos = g_server.last("EndOfStream");
	fprintf(stderr, "EndOfStream: %s\n", eos.dump().c_str());
	CHECK(eos["last_seq_no"].get<int>() > 30);
	CHECK(eos["last_seq_no"] == eos["_audio_received"]);
	CHECK(shown(ORIG) == "Speechmatics Captions Ready!");
}

static void test_mute_mid_sentence_closes_utterance()
{
	g_server.start();
	create_plugin();
	start_and_listen();
	CHECK(g_server.pings >= 1); // 음소거가 길어도 연결 유지 (3분 무통신이면 서버가 끊음)
	g_server.send(transcript("AddPartialTranscript", {{"half"}, {"a"}}, 0, 1));
	CHECK(wait_for([] { return shown(ORIG) == "half a"; }));
	std::this_thread::sleep_for(1500ms);
	CHECK(g_server.count("ForceEndOfUtterance") == 0); // 오디오가 흐르는 동안은 보내지 않음
	obs_source_set_muted(g_audio, true);
	CHECK(wait_for([] { return g_server.count("ForceEndOfUtterance") == 1; }, 3s));
	std::this_thread::sleep_for(2s);
	CHECK(g_server.count("ForceEndOfUtterance") == 1);
}

static void test_unsupported_translation_is_reported()
{
	g_server.warning = {{"message", "Warning"},
			    {"type", "unsupported_translation_pair"},
			    {"reason", "ko to ja is not supported"}};
	g_server.start();
	create_plugin({{"display_mode", "translation"}, {"language", "ko"}, {"target_lang", "ja"}});
	click("start_stop");
	CHECK(wait_for([] { return shown(ORIG).find("ko to ja is not supported") != std::string::npos; }));
}

static void test_start_message()
{
	g_server.start();
	create_plugin({{"display_mode", "both"}, {"language", "ko"}, {"target_lang", "en"}, {"eou_silence", 0.7}});
	start_and_listen();
	json m = g_server.last_start();
	CHECK(m["audio_format"] == json({{"type", "raw"}, {"encoding", "pcm_s16le"}, {"sample_rate", 16000}}));
	json t = m["transcription_config"];
	CHECK(t["language"] == "ko");
	CHECK(t["enable_partials"] == true);
	CHECK(t["conversation_config"]["end_of_utterance_silence_trigger"] == 0.7);
	CHECK(m["translation_config"]["target_languages"] == json::array({"en"}));
}

#define TEST(name) {#name, test_##name}
static const std::vector<std::pair<std::string, void (*)()>> TESTS = {
	TEST(start_message),
	TEST(partial_follows_final_with_space),
	TEST(punctuation_final_attaches_to_previous),
	TEST(japanese_has_no_word_spaces),
	TEST(caption_holds_after_utterance_then_clears),
	TEST(next_utterance_replaces_previous),
	TEST(late_translation_is_shown_and_not_mixed),
	TEST(caption_length_is_bounded_without_utterance_end),
	TEST(unsupported_translation_is_reported),
	TEST(reconnects_after_network_drop),
	TEST(bad_key_stops_and_keeps_message),
	TEST(busy_server_is_retried_with_delay),
	TEST(delete_after_error_does_not_crash),
	TEST(restart_after_error_sends_audio_once),
	TEST(test_button_shows_result),
	TEST(test_button_keeps_error),
	TEST(test_button_during_captioning_is_ignored),
	TEST(button_mashing_then_delete),
	TEST(end_of_stream_counts_sent_audio),
	TEST(mute_mid_sentence_closes_utterance),
};

int main(int argc, char **argv)
{
	for (const auto &t : TESTS) {
		if (argc < 2) {
			puts(t.first.c_str());
			continue;
		}
		if (t.first != argv[1])
			continue;
		setup();
		t.second();
		teardown();
		printf("PASS %s\n", argv[1]);
		fflush(stdout);
		_exit(0); // libobs 전역 정리는 시험 대상이 아님
	}
	return argc < 2 ? 0 : 2;
}
