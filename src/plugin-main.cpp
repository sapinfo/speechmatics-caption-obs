/*
 * Speechmatics Captions for OBS
 * Real-time speech-to-text captions using Speechmatics RT API
 *
 * 오디오 캡처 → Speechmatics 전송 → 실시간 자막 표시
 *
 * 스레드 모델:
 *  - UI/핫키 스레드: start/stop/test/update/destroy — control_mutex로 직렬화
 *  - WebSocket 스레드: 메시지 콜백 — 설정은 session 스냅샷만 읽음 (settings 직접 접근 금지)
 *  - 오디오 스레드: audio_capture_callback — websocket/resampler는 콜백 해제 후에만 파괴
 *  - tick 스레드: 재연결, 자막 유지시간 만료, 음소거 시 발화 마감
 *  - 렌더 스레드: get_width/height/video_render — display_mode는 atomic
 */

#include <obs-module.h>
#include <media-io/audio-resampler.h>
#include <plugin-support.h>

#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXSocketTLSOptions.h>
#include <nlohmann/json.hpp>

#ifdef __APPLE__
#include <Security/Security.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

using json = nlohmann::json;
using steady = std::chrono::steady_clock;

#ifndef SPEECHMATICS_RT_URL
#define SPEECHMATICS_RT_URL "wss://eu.rt.speechmatics.com/v2"
#endif

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

static constexpr int TICK_INTERVAL_MS = 100;
// 서버는 오디오도 ping도 없이 3분이 지나면 세션을 끊는다 (긴 음소거). 죽은 연결도 이걸로 감지한다
static constexpr int PING_INTERVAL_SEC = 30;
static constexpr int HANDSHAKE_TIMEOUT_SEC = 10;
// 발화 도중 오디오가 이만큼 끊기면(음소거, 미디어 정지) 발화를 강제로 마감한다.
// 서버는 오디오가 와야 무음을 감지하므로 그냥 두면 미완성 자막이 화면에 남는다
static constexpr int64_t AUDIO_GAP_MS = 1000;
// 재연결 대기: 네트워크 끊김은 3초부터, 서버가 거절한 경우는 5초부터 (문서: 최소 5~10초) 두 배씩
static constexpr int NETWORK_RETRY_MS = 3000;
static constexpr int SERVER_RETRY_MS = 5000;
static constexpr int MAX_RETRY_MS = 30000;
// 서버가 자막 하나 없이 연속으로 이만큼 거절하면 포기 (무한 재연결 방지)
static constexpr int MAX_SERVER_REJECTS = 5;
// 발화 경계 없이 계속 말할 때 화면에 남길 최대 글자 수
static constexpr size_t MAX_CAPTION_CHARS = 200;

static constexpr steady::time_point NEVER = steady::time_point::max();

enum display_mode_t { DISPLAY_ORIGINAL = 0, DISPLAY_TRANSLATION = 1, DISPLAY_BOTH = 2 };

static display_mode_t parse_display_mode(const char *s)
{
	if (s && strcmp(s, "translation") == 0)
		return DISPLAY_TRANSLATION;
	if (s && strcmp(s, "both") == 0)
		return DISPLAY_BOTH;
	return DISPLAY_ORIGINAL;
}

// 세션 설정 — 시작할 때 복사해 두고 WebSocket 스레드는 그 복사본만 읽는다
struct session_config {
	std::string api_key;
	std::string language{"ko"};
	std::string target_lang{"en"};
	display_mode_t display_mode{DISPLAY_ORIGINAL};
	float eou_silence{0.5f};  // end_of_utterance_silence_trigger (conversation_config)
	int caption_hold_ms{4000}; // 발화가 끝난 뒤 자막 유지 시간 (0 = 다음 발화까지)
};

// 텍스트 스타일 — UI 스레드가 쓰고 WebSocket/tick 스레드가 읽으므로 style_mutex로 보호
struct text_style {
	int font_size{48};
	std::string font_face{"Apple SD Gothic Neo"};
	std::string font_style{"Regular"};
	int font_flags{0};
	uint32_t color1{0xFFFFFFFF}; // ABGR (OBS 내부 포맷)
	uint32_t color2{0xFFFFFFFF};
	bool outline{false};
	bool drop_shadow{false};
	int custom_width{0};
	bool word_wrap{false};
};

// 서버가 보낸 글 조각. 구두점은 앞뒤 단어에 붙여야 하므로 양 끝의 붙임 여부를 함께 둔다
struct text_segment {
	std::string text;
	bool attach_front{false};
	bool attach_back{false};

	void append(const text_segment &next, const std::string &delimiter)
	{
		if (next.text.empty())
			return;
		if (text.empty()) {
			*this = next;
			return;
		}
		if (!attach_back && !next.attach_front)
			text += delimiter;
		text += next.text;
		attach_back = next.attach_back;
	}
};

// ─── 소스 데이터 구조체 ───
struct speechmatics_caption_data {
	obs_source_t *source{nullptr};
	obs_source_t *text_source{nullptr};       // 원문용
	obs_source_t *text_source_trans{nullptr}; // 번역용

	// 핫키
	obs_hotkey_id hotkey_id{OBS_INVALID_HOTKEY_ID};

	// start/stop/test/update/destroy 직렬화 (UI 스레드와 핫키 스레드)
	std::mutex control_mutex;

	// 설정 (control_mutex 보유 시에만 접근)
	session_config settings;
	std::string audio_source_name;

	// 현재 세션의 설정 스냅샷 (WebSocket 스레드 시작 전에만 기록)
	session_config session;

	// 렌더 스레드용
	std::atomic<int> display_mode{DISPLAY_ORIGINAL};

	std::mutex style_mutex;
	text_style style;

	// WebSocket
	std::unique_ptr<ix::WebSocket> websocket;      // 캡셔닝용
	std::unique_ptr<ix::WebSocket> test_websocket; // 연결 테스트용 (진행 중인 자막과 분리)
	std::atomic<bool> test_running{false};
	std::atomic<bool> captioning{false};  // 시작~정지. 오류로 멈춘 상태도 정지 전까지는 true
	std::atomic<bool> recognized{false};  // RecognitionStarted 수신 (오디오 전송 가능)
	std::atomic<bool> stopping{false};    // 정지 중의 Close 콜백 무시용
	std::atomic<bool> fatal_error{false}; // 재시도해도 소용없는 오류 (오류 문구를 남겨 둠)

	// 재연결 — WebSocket 스레드가 예약하고 tick 스레드가 실행
	std::atomic<int64_t> reconnect_at_ms{0};   // 0 = 예약 없음
	std::atomic<bool> failure_handled{false};  // 이번 연결의 실패를 이미 처리함
	int network_failures{0};                   // WebSocket 스레드 전용
	int server_rejects{0};                     // WebSocket 스레드 전용

	// 오디오 캡처
	obs_source_t *audio_source{nullptr};
	// Audio resampler (OBS project SR/layout -> 16kHz mono s16le with anti-aliasing)
	audio_resampler_t *resampler{nullptr};
	std::atomic<int> sent_chunks{0}; // 이번 연결에서 보낸 오디오 메시지 수 (EndOfStream용)
	std::atomic<int64_t> last_audio_ms{0};

	// tick 스레드
	std::thread tick_thread;
	std::mutex tick_mutex;
	std::condition_variable tick_cv;
	bool tick_stop{false};

	// 자막 상태 (text_mutex 보호)
	std::mutex text_mutex;
	std::string word_delimiter{" "};
	text_segment final_text;
	text_segment trans_final;
	bool utterance_open{false};    // 발화의 글을 받았고 아직 EndOfUtterance가 오지 않음
	bool force_eou_sent{false};    // 이번 발화에 ForceEndOfUtterance를 이미 보냄
	double last_final_end{0.0};    // 마지막 확정 원문의 끝 시각 (초)
	std::deque<double> utterance_ends; // 번역이 아직 따라잡지 못한 발화 경계들
	double trans_utterance_start{0.0}; // 지금 표시 중인 번역 발화의 시작 경계
	steady::time_point clear_deadline{NEVER};
	int turn_count{0};
};

static int64_t steady_now_ms()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(steady::now().time_since_epoch()).count();
}

// ─── TLS ───
#ifdef __APPLE__
// IXWebSocket의 mbedTLS 백엔드는 macOS 시스템 인증서를 읽지 못한다 → 키체인의 루트 인증서를
// PEM으로 내보내 메모리 CA로 넘긴다 (최초 1회)
static const std::string &macos_root_ca_pem()
{
	static const std::string pem = [] {
		std::string out;
		CFArrayRef anchors = nullptr;
		if (SecTrustCopyAnchorCertificates(&anchors) != errSecSuccess || !anchors)
			return out;
		CFDataRef data = nullptr;
		if (SecItemExport(anchors, kSecFormatPEMSequence, 0, nullptr, &data) == errSecSuccess && data) {
			out.assign(reinterpret_cast<const char *>(CFDataGetBytePtr(data)),
				   (size_t)CFDataGetLength(data));
			CFRelease(data);
		}
		CFRelease(anchors);
		return out;
	}();
	return pem;
}
#endif

static std::unique_ptr<ix::WebSocket> create_websocket(const std::string &api_key)
{
	auto ws = std::make_unique<ix::WebSocket>();
	ws->setUrl(SPEECHMATICS_RT_URL);

	ix::WebSocketHttpHeaders headers;
	headers["Authorization"] = "Bearer " + api_key;
	ws->setExtraHeaders(headers);
	ws->setHandshakeTimeout(HANDSHAKE_TIMEOUT_SEC);
	ws->setPingInterval(PING_INTERVAL_SEC);
	// IXWebSocket의 자동 재연결은 끊긴 직후 첫 시도를 기다리지 않고 오류 종류도 가리지 않는다.
	// 재연결은 tick 스레드가 직접 한다
	ws->disableAutomaticReconnection();

#ifdef __APPLE__
	const std::string &pem = macos_root_ca_pem();
	if (pem.empty()) {
		obs_log(LOG_WARNING, "Could not load root certificates from the keychain");
	} else {
		ix::SocketTLSOptions tls;
		tls.caFile = pem; // PEM 본문을 넣으면 IXWebSocket이 메모리 CA로 인식
		ws->setTLSOptions(tls);
	}
#endif
	return ws;
}

// ─── 텍스트 표시 업데이트 ───
static void update_source_text(speechmatics_caption_data *data, obs_source_t *src, const char *text)
{
	if (!src)
		return;

	text_style st;
	{
		std::lock_guard<std::mutex> lock(data->style_mutex);
		st = data->style;
	}

	obs_data_t *font = obs_data_create();
	obs_data_set_string(font, "face", st.font_face.c_str());
	obs_data_set_int(font, "size", st.font_size);
	obs_data_set_string(font, "style", st.font_style.c_str());
	obs_data_set_int(font, "flags", st.font_flags);

	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "text", text);
	obs_data_set_obj(s, "font", font);

#ifdef _WIN32
	// text_gdiplus 속성
	obs_data_set_int(s, "color", st.color1);
	obs_data_set_int(s, "opacity", 100);
	obs_data_set_bool(s, "outline", st.outline);
	obs_data_set_int(s, "outline_size", 4);
	obs_data_set_int(s, "outline_color", 0x000000);
	obs_data_set_int(s, "outline_opacity", 100);
	if (st.custom_width > 0) {
		// gdiplus는 extents를 그대로 소스 크기로 쓴다(자동 높이 없음). cy가 0이면 아무것도
		// 보이지 않으므로 세 줄 높이의 고정 상자를 준다
		obs_data_set_bool(s, "extents", true);
		obs_data_set_int(s, "extents_cx", st.custom_width);
		obs_data_set_int(s, "extents_cy", (int)(st.font_size * 1.4 * 3));
		obs_data_set_bool(s, "extents_wrap", st.word_wrap);
	} else {
		obs_data_set_bool(s, "extents", false);
	}
#else
	// text_ft2_source_v2 속성
	obs_data_set_int(s, "color1", st.color1);
	obs_data_set_int(s, "color2", st.color2);
	obs_data_set_bool(s, "outline", st.outline);
	obs_data_set_bool(s, "drop_shadow", st.drop_shadow);
	obs_data_set_int(s, "custom_width", st.custom_width);
	obs_data_set_bool(s, "word_wrap", st.word_wrap);
#endif

	obs_source_update(src, s);

	obs_data_release(font);
	obs_data_release(s);
}

static void update_text_display(speechmatics_caption_data *data, const char *text)
{
	update_source_text(data, data->text_source, text);
}

static void update_trans_display(speechmatics_caption_data *data, const char *text)
{
	update_source_text(data, data->text_source_trans, text);
}

// ─── 오디오 캡처 콜백 ───
// Uses OBS's audio_resampler to convert the project's actual SR/layout to
// 16kHz mono int16 with proper anti-aliasing, instead of naive 3:1 decimation
// (which would alias any content above ~5.3kHz into the passband).
static void audio_capture_callback(void *param, obs_source_t *, const struct audio_data *audio, bool muted)
{
	auto *data = static_cast<speechmatics_caption_data *>(param);

	if (!data->recognized || muted)
		return;
	if (!audio->data[0] || audio->frames == 0)
		return;

	uint8_t *output[MAX_AV_PLANES] = {0};
	uint32_t out_frames = 0;
	uint64_t ts_offset = 0;
	bool ok = audio_resampler_resample(data->resampler, output, &out_frames, &ts_offset,
					   reinterpret_cast<const uint8_t *const *>(audio->data), audio->frames);
	if (!ok || out_frames == 0 || !output[0])
		return;

	auto sent = data->websocket->sendBinary(
		std::string(reinterpret_cast<const char *>(output[0]), out_frames * sizeof(int16_t)));
	if (sent.success)
		data->sent_chunks++;
	data->last_audio_ms = steady_now_ms();
}

// ─── 메시지에서 텍스트 추출 ───
static text_segment extract_text(const json &msg, const std::string &delimiter)
{
	text_segment out;
	if (!msg.contains("results"))
		return out;

	for (const auto &r : msg["results"]) {
		text_segment piece;
		// Translation 형식: results[].content / Transcription 형식: results[].alternatives[].content
		if (r.contains("content") && r["content"].is_string())
			piece.text = r["content"].get<std::string>();
		else if (r.contains("alternatives") && !r["alternatives"].empty())
			piece.text = r["alternatives"][0].value("content", "");

		std::string attaches = r.value("attaches_to", "none");
		piece.attach_front = attaches == "previous" || attaches == "both";
		piece.attach_back = attaches == "next" || attaches == "both";
		out.append(piece, delimiter);
	}
	return out;
}

// 앞부분을 잘라 MAX_CAPTION_CHARS 이내로 줄인다. UTF-8 글자와 단어 중간은 자르지 않는다
static void limit_length(std::string &text)
{
	auto is_char_start = [](char c) {
		return ((unsigned char)c & 0xC0) != 0x80;
	};
	size_t chars = (size_t)std::count_if(text.begin(), text.end(), is_char_start);
	if (chars <= MAX_CAPTION_CHARS)
		return;

	size_t cut = 0;
	for (size_t skip = chars - MAX_CAPTION_CHARS; cut < text.size(); cut++) {
		if (is_char_start(text[cut]) && skip-- == 0)
			break;
	}
	size_t space = text.find(' ', cut);
	if (space != std::string::npos)
		cut = space + 1;
	text.erase(0, cut);
}

// 한국어/영어 등은 띄어 쓰고 일본어/중국어는 붙여 쓴다 (서버가 알려주지 않을 때의 기본값)
static std::string default_delimiter(const std::string &language)
{
	return language == "ja" || language == "cmn" ? "" : " ";
}

static void reset_caption_state(speechmatics_caption_data *data)
{
	std::lock_guard<std::mutex> lock(data->text_mutex);
	data->word_delimiter = default_delimiter(data->session.language);
	data->final_text = {};
	data->trans_final = {};
	data->utterance_open = false;
	data->force_eou_sent = false;
	data->last_final_end = 0.0;
	data->utterance_ends.clear();
	data->trans_utterance_start = 0.0;
	data->clear_deadline = NEVER;
}

// 자막을 지울 시각을 정한다 (text_mutex 보유 상태에서 호출)
static void arm_clear_deadline(speechmatics_caption_data *data)
{
	data->clear_deadline = data->session.caption_hold_ms > 0
				       ? steady::now() + std::chrono::milliseconds(data->session.caption_hold_ms)
				       : NEVER;
}

// 새 글이 왔을 때: 이미 예약돼 있으면 미룬다. EndOfUtterance를 끈 경우에는 글이 멎은 때부터 센다
static void extend_clear_deadline(speechmatics_caption_data *data)
{
	if (data->clear_deadline != NEVER || data->session.eou_silence <= 0.0f)
		arm_clear_deadline(data);
}

// ─── 실패 처리와 재연결 ───
enum class failure { network, server, fatal };

static failure classify_error_type(const std::string &type)
{
	static const char *fatal[] = {"invalid_message",    "invalid_model",  "invalid_language",
				      "invalid_config",     "not_authorised", "invalid_audio_type",
				      "not_allowed",        "protocol_error", "invalid_output_format",
				      "timelimit_exceeded"};
	for (const char *f : fatal)
		if (type == f)
			return failure::fatal;
	return failure::server; // quota_exceeded(동시 접속 초과), job_error, idle/session_timeout 등
}

static failure classify_close_code(int code)
{
	switch (code) {
	case 1003: // protocol_error
	case 4001: // not_authorised
	case 4003: // not_allowed
	case 4004: // invalid_model
	case 4006: // timelimit_exceeded
		return failure::fatal;
	case 1006: // 비정상 종료 (네트워크 끊김, ping 무응답)
		return failure::network;
	default:
		return failure::server;
	}
}

// WebSocket 스레드에서 호출. 연결 하나의 실패는 한 번만 처리한다
static void handle_failure(speechmatics_caption_data *data, failure kind, const std::string &reason)
{
	data->recognized = false;
	if (data->stopping || data->failure_handled.exchange(true))
		return;

	int delay = NETWORK_RETRY_MS;
	int attempts = 0;
	if (kind == failure::network) {
		attempts = data->network_failures++;
	} else if (kind == failure::server) {
		delay = SERVER_RETRY_MS;
		attempts = data->server_rejects++;
		if (data->server_rejects > MAX_SERVER_REJECTS)
			kind = failure::fatal;
	}

	{
		std::lock_guard<std::mutex> lock(data->text_mutex);
		data->clear_deadline = NEVER; // 상태 문구는 지우지 않는다
		data->utterance_open = false;
	}
	update_trans_display(data, "");

	if (kind == failure::fatal) {
		data->fatal_error = true;
		obs_log(LOG_ERROR, "Captioning halted: %s", reason.c_str());
		update_text_display(data, ("Error: " + reason).c_str());
		return;
	}

	delay = std::min(delay << std::min(attempts, 4), MAX_RETRY_MS);
	obs_log(LOG_WARNING, "Connection lost (%s), reconnecting in %d ms", reason.c_str(), delay);
	update_text_display(data, ("Reconnecting: " + reason).c_str());
	data->reconnect_at_ms = steady_now_ms() + delay;
}

// ─── StartRecognition 메시지 ───
static json build_start_message(const session_config &cfg)
{
	json msg;
	msg["message"] = "StartRecognition";
	msg["audio_format"] = {{"type", "raw"}, {"encoding", "pcm_s16le"}, {"sample_rate", 16000}};
	msg["transcription_config"] = {
		{"language", cfg.language}, {"enable_partials", true}, {"operating_point", "enhanced"}};

	// End-of-utterance: conversation_config 안에 배치 (API 스키마 요구)
	if (cfg.eou_silence > 0.0f) {
		double eou = std::round(cfg.eou_silence * 10.0) / 10.0;
		msg["transcription_config"]["conversation_config"] = {{"end_of_utterance_silence_trigger", eou}};
	}

	if (cfg.display_mode != DISPLAY_ORIGINAL && !cfg.target_lang.empty()) {
		msg["translation_config"] = {{"target_languages", json::array({cfg.target_lang})},
					     {"enable_partials", true}};
	}
	return msg;
}

static void send_end_of_stream(ix::WebSocket *ws, int last_seq_no)
{
	ws->sendText(json{{"message", "EndOfStream"}, {"last_seq_no", last_seq_no}}.dump());
}

// ─── 원문 (text_mutex 보유 상태에서 호출) ───
static void handle_transcript(speechmatics_caption_data *data, const json &msg, bool is_final)
{
	text_segment segment = extract_text(msg, data->word_delimiter);
	if (segment.text.empty())
		return;

	// 유지 중이던 지난 발화의 자막은 새 발화의 첫 글이 오면 바뀐다 (final_text는 이미 비어 있음)
	if (!data->utterance_open) {
		data->utterance_open = true;
		data->force_eou_sent = false;
	}
	extend_clear_deadline(data);

	text_segment line = data->final_text;
	line.append(segment, data->word_delimiter);
	limit_length(line.text);

	if (is_final) {
		data->final_text = line;
		data->last_final_end = msg.value("metadata", json::object()).value("end_time", 0.0);
		data->server_rejects = 0; // 실제로 동작하는 세션
		data->turn_count++;
		obs_log(LOG_INFO, "[Final %d] %s", data->turn_count, segment.text.c_str());
	}
	if (data->session.display_mode != DISPLAY_TRANSLATION)
		update_text_display(data, line.text.c_str());
}

// ─── 번역 (text_mutex 보유 상태에서 호출) ───
// 번역은 원문보다 늦게, 때로는 EndOfUtterance나 다음 발화보다도 늦게 온다. 어느 발화의 번역인지는
// 도착 순서가 아니라 시작 시각으로 가린다
static void handle_translation(speechmatics_caption_data *data, const json &msg, bool is_final)
{
	std::string delimiter = default_delimiter(data->session.target_lang);
	text_segment segment = extract_text(msg, delimiter);
	if (segment.text.empty())
		return;

	double start = msg["results"][0].value("start_time", 0.0);
	while (!data->utterance_ends.empty() && start >= data->utterance_ends.front()) {
		data->trans_utterance_start = data->utterance_ends.front();
		data->utterance_ends.pop_front();
		data->trans_final = {};
	}
	if (start < data->trans_utterance_start)
		return; // 이미 다음 발화의 번역으로 넘어간 뒤 도착한 지난 발화

	extend_clear_deadline(data);

	text_segment line = data->trans_final;
	line.append(segment, delimiter);
	limit_length(line.text);
	if (is_final)
		data->trans_final = line;

	if (data->session.display_mode == DISPLAY_BOTH)
		update_trans_display(data, line.text.c_str());
	else if (data->session.display_mode == DISPLAY_TRANSLATION)
		update_text_display(data, line.text.c_str());
}

// ─── Speechmatics 메시지 처리 (WebSocket 스레드) ───
static void handle_speechmatics_message(speechmatics_caption_data *data, ix::WebSocket *ws,
					const std::string &msg_str)
{
	try {
		json msg = json::parse(msg_str);
		std::string type = msg.value("message", "");

		if (type == "RecognitionStarted") {
			{
				std::lock_guard<std::mutex> lock(data->text_mutex);
				json pack = msg.value("language_pack_info", json::object());
				data->word_delimiter = pack.value("word_delimiter", data->word_delimiter);
			}
			data->network_failures = 0;
			data->last_audio_ms = steady_now_ms();
			data->recognized = true;
			update_text_display(data, "Listening...");
			obs_log(LOG_INFO, "RecognitionStarted received");
		} else if (type == "AddPartialTranscript" || type == "AddTranscript") {
			std::lock_guard<std::mutex> lock(data->text_mutex);
			handle_transcript(data, msg, type == "AddTranscript");
		} else if (type == "AddPartialTranslation" || type == "AddTranslation") {
			std::lock_guard<std::mutex> lock(data->text_mutex);
			handle_translation(data, msg, type == "AddTranslation");
		} else if (type == "EndOfUtterance") {
			// 화면의 자막은 유지 시간 동안 남기고, 다음 글부터 새 줄로 시작한다
			std::lock_guard<std::mutex> lock(data->text_mutex);
			if (data->session.display_mode != DISPLAY_ORIGINAL &&
			    (data->utterance_ends.empty() || data->utterance_ends.back() < data->last_final_end))
				data->utterance_ends.push_back(data->last_final_end);
			data->final_text = {};
			data->utterance_open = false;
			arm_clear_deadline(data);
		} else if (type == "Warning") {
			std::string reason = msg.value("reason", "");
			std::string warning = msg.value("type", "");
			obs_log(LOG_WARNING, "Speechmatics warning [%s]: %s", warning.c_str(), reason.c_str());
			// 번역이 아예 나오지 않는 경우라서 화면에 까닭을 보여준다
			if (warning == "unsupported_translation_pair") {
				std::string text = "Translation unavailable: " + reason;
				if (data->session.display_mode == DISPLAY_BOTH)
					update_trans_display(data, text.c_str());
				else
					update_text_display(data, text.c_str());
			}
		} else if (type == "Error") {
			std::string reason = msg.value("reason", "Unknown error");
			std::string error = msg.value("type", "");
			obs_log(LOG_ERROR, "Speechmatics error [%s]: %s", error.c_str(), reason.c_str());
			handle_failure(data, classify_error_type(error), reason);
			ws->close();
		}
	} catch (const std::exception &e) {
		obs_log(LOG_WARNING, "JSON parse error: %s", e.what());
	}
}

// ─── WebSocket 콜백 (캡셔닝) ───
static void on_websocket_message(speechmatics_caption_data *data, ix::WebSocket *ws,
				 const ix::WebSocketMessagePtr &msg)
{
	switch (msg->type) {
	case ix::WebSocketMessageType::Open: {
		reset_caption_state(data);
		data->sent_chunks = 0;
		std::string start = build_start_message(data->session).dump();
		ws->sendText(start);
		obs_log(LOG_INFO, "Connected, StartRecognition sent: %s", start.c_str());
		update_text_display(data, "Waiting for recognition...");
		break;
	}
	case ix::WebSocketMessageType::Message:
		handle_speechmatics_message(data, ws, msg->str);
		break;

	case ix::WebSocketMessageType::Error: {
		int status = msg->errorInfo.http_status;
		obs_log(LOG_ERROR, "WS error: %s (status=%d)", msg->errorInfo.reason.c_str(), status);
		bool rejected = status == 400 || status == 401 || status == 403 || status == 404;
		handle_failure(data, rejected ? failure::fatal : failure::network, msg->errorInfo.reason);
		break;
	}
	case ix::WebSocketMessageType::Close: {
		int code = msg->closeInfo.code;
		obs_log(LOG_INFO, "WS closed (code=%d, reason=%s)", code, msg->closeInfo.reason.c_str());
		handle_failure(data, classify_close_code(code),
			       msg->closeInfo.reason.empty() ? "Connection closed" : msg->closeInfo.reason);
		break;
	}
	default:
		break;
	}
}

// ─── tick 스레드 ───
static void tick_loop(speechmatics_caption_data *data)
{
	std::unique_lock<std::mutex> tick_lock(data->tick_mutex);
	while (!data->tick_cv.wait_for(tick_lock, std::chrono::milliseconds(TICK_INTERVAL_MS),
				       [data] { return data->tick_stop; })) {
		// 예약된 재연결. stop()은 이미 끝난 run 스레드를 정리하고 start()가 새로 띄운다
		int64_t reconnect_at = data->reconnect_at_ms;
		if (reconnect_at != 0 && steady_now_ms() >= reconnect_at) {
			data->reconnect_at_ms = 0;
			data->websocket->stop();
			data->failure_handled = false;
			data->websocket->start();
		}

		std::lock_guard<std::mutex> lock(data->text_mutex);
		if (data->recognized && data->utterance_open && !data->force_eou_sent &&
		    steady_now_ms() - data->last_audio_ms >= AUDIO_GAP_MS) {
			data->websocket->sendText(R"({"message":"ForceEndOfUtterance"})");
			data->force_eou_sent = true;
			obs_log(LOG_INFO, "Audio stopped during speech, forcing end of utterance");
		}
		if (steady::now() >= data->clear_deadline) {
			data->clear_deadline = NEVER;
			data->final_text = {};
			update_text_display(data, "");
			update_trans_display(data, "");
		}
	}
}

// ─── 연결 테스트 정리 (control_mutex 보유 상태에서 호출) ───
static void stop_test_connection(speechmatics_caption_data *data)
{
	data->test_websocket.reset(); // 소멸자가 run 스레드를 join
	data->test_running = false;
}

// ─── 캡셔닝 중지 (control_mutex 보유 상태에서 호출) ───
static void stop_captioning(speechmatics_caption_data *data)
{
	if (!data->captioning)
		return;

	data->stopping = true;

	// 1. 오디오 콜백 해제 — 이후 오디오 스레드는 websocket/resampler에 접근하지 않는다
	obs_source_remove_audio_capture_callback(data->audio_source, audio_capture_callback, data);
	obs_source_release(data->audio_source);
	data->audio_source = nullptr;

	// 2. tick 스레드 종료 — 이후 재연결이 일어나지 않는다
	{
		std::lock_guard<std::mutex> lock(data->tick_mutex);
		data->tick_stop = true;
	}
	data->tick_cv.notify_all();
	data->tick_thread.join();

	// 3. 세션 종료
	if (data->recognized) {
		send_end_of_stream(data->websocket.get(), data->sent_chunks);
		obs_log(LOG_INFO, "EndOfStream sent (last_seq_no=%d)", data->sent_chunks.load());
	}
	data->websocket.reset(); // 소멸자가 run 스레드를 join

	audio_resampler_destroy(data->resampler);
	data->resampler = nullptr;

	data->recognized = false;
	data->reconnect_at_ms = 0;
	data->captioning = false;
	data->stopping = false;
	update_text_display(data, "Speechmatics Captions Ready!");
	update_trans_display(data, "");
	obs_log(LOG_INFO, "Captioning stopped");
}

// ─── 캡셔닝 시작 (control_mutex 보유 상태에서 호출) ───
static void start_captioning(speechmatics_caption_data *data)
{
	stop_captioning(data);
	stop_test_connection(data);

	if (data->settings.api_key.empty()) {
		update_text_display(data, "[Enter API Key first!]");
		return;
	}

	obs_source_t *audio_src = obs_get_source_by_name(data->audio_source_name.c_str());
	if (!audio_src) {
		update_text_display(data, "[Select Audio Source!]");
		return;
	}

	// Create resampler matching OBS project audio -> 16kHz mono s16le with
	// proper anti-aliasing. Honors the actual project SR (not hardcoded 48k).
	struct obs_audio_info oai = {};
	if (!obs_get_audio_info(&oai)) {
		oai.samples_per_sec = 48000;
		oai.speakers = SPEAKERS_STEREO;
	}
	struct resample_info src_info = {};
	src_info.samples_per_sec = oai.samples_per_sec;
	src_info.format = AUDIO_FORMAT_FLOAT_PLANAR;
	src_info.speakers = oai.speakers;
	struct resample_info dst_info = {};
	dst_info.samples_per_sec = 16000;
	dst_info.format = AUDIO_FORMAT_16BIT;
	dst_info.speakers = SPEAKERS_MONO;

	data->resampler = audio_resampler_create(&dst_info, &src_info);
	if (!data->resampler) {
		obs_log(LOG_ERROR, "Failed to create audio resampler (%u Hz -> 16 kHz)", oai.samples_per_sec);
		update_text_display(data, "Error: audio resampler init failed");
		obs_source_release(audio_src);
		return;
	}
	obs_log(LOG_INFO, "Audio resampler: %u Hz (%d ch) -> 16000 Hz mono", oai.samples_per_sec, (int)oai.speakers);

	// 세션 스냅샷과 상태 초기화 — 아직 다른 스레드가 없다
	data->session = data->settings;
	data->display_mode = data->session.display_mode;
	data->fatal_error = false;
	data->failure_handled = false;
	data->reconnect_at_ms = 0;
	data->network_failures = 0;
	data->server_rejects = 0;
	data->turn_count = 0;
	reset_caption_state(data);

	update_text_display(data, "Connecting...");
	update_trans_display(data, "");

	data->websocket = create_websocket(data->session.api_key);
	ix::WebSocket *ws = data->websocket.get();
	ws->setOnMessageCallback([data, ws](const ix::WebSocketMessagePtr &msg) { on_websocket_message(data, ws, msg); });

	data->captioning = true;

	// recognized=false이므로 RecognitionStarted 전에는 오디오를 보내지 않는다
	data->audio_source = audio_src;
	obs_source_add_audio_capture_callback(audio_src, audio_capture_callback, data);

	ws->start();
	data->tick_stop = false;
	data->tick_thread = std::thread(tick_loop, data);
	obs_log(LOG_INFO, "Caption started, waiting for connection...");
}

// ─── 연결 테스트 (오디오 없이, control_mutex 보유 상태에서 호출) ───
// 실제 자막과 같은 설정으로 세션을 열어 키와 언어 설정까지 확인하고 바로 닫는다
static void test_connection(speechmatics_caption_data *data)
{
	stop_test_connection(data);

	if (data->settings.api_key.empty()) {
		update_text_display(data, "[Enter API Key first!]");
		return;
	}

	update_text_display(data, "Testing connection...");
	data->test_running = true;
	data->test_websocket = create_websocket(data->settings.api_key);
	ix::WebSocket *ws = data->test_websocket.get();
	std::string start = build_start_message(data->settings).dump();
	auto has_result = std::make_shared<bool>(false); // 결과 문구를 연결 종료 메시지가 덮지 않도록

	auto show = [data, has_result](const std::string &text) {
		*has_result = true;
		update_text_display(data, text.c_str());
		obs_log(LOG_INFO, "Test connection: %s", text.c_str());
	};

	ws->setOnMessageCallback([data, ws, start, has_result, show](const ix::WebSocketMessagePtr &msg) {
		switch (msg->type) {
		case ix::WebSocketMessageType::Open:
			ws->sendText(start);
			break;
		case ix::WebSocketMessageType::Message:
			try {
				json resp = json::parse(msg->str);
				std::string type = resp.value("message", "");
				if (type == "RecognitionStarted") {
					show("Connection OK!");
					// 바로 세션 종료 (사용량 소진 방지)
					send_end_of_stream(ws, 0);
				} else if (type == "Warning" &&
					   resp.value("type", "") == "unsupported_translation_pair") {
					show("Connection OK, but translation is unavailable: " +
					     resp.value("reason", ""));
				} else if (type == "EndOfTranscript") {
					// close()는 비동기라 이 콜백에서 불러도 된다 (stop()은 자기 자신을 join)
					ws->close();
				} else if (type == "Error") {
					show("Error: " + resp.value("reason", "Unknown error"));
					ws->close();
				}
			} catch (const std::exception &e) {
				obs_log(LOG_WARNING, "JSON parse error: %s", e.what());
			}
			break;
		case ix::WebSocketMessageType::Error:
			show("Error: " + msg->errorInfo.reason);
			data->test_running = false;
			break;
		case ix::WebSocketMessageType::Close:
			if (!*has_result)
				show("Error: connection closed " + msg->closeInfo.reason);
			data->test_running = false;
			break;
		default:
			break;
		}
	});

	ws->start();
}

// Centralized settings -> data loader. Used by create(), update(), buttons and hotkey.
// Any new settings field belongs here (and only here) so all entry points stay in sync.
// Caller must hold control_mutex (or be in create()).
static void load_settings_into_data(speechmatics_caption_data *data, obs_data_t *settings)
{
	session_config &cfg = data->settings;
	cfg.api_key = obs_data_get_string(settings, "api_key");
	cfg.language = obs_data_get_string(settings, "language");
	cfg.target_lang = obs_data_get_string(settings, "target_lang");
	cfg.display_mode = parse_display_mode(obs_data_get_string(settings, "display_mode"));
	cfg.eou_silence = (float)obs_data_get_double(settings, "eou_silence");
	cfg.caption_hold_ms = (int)std::lround(obs_data_get_double(settings, "caption_hold") * 1000.0);
	data->audio_source_name = obs_data_get_string(settings, "audio_source");

	// 진행 중에는 세션의 표시 모드를 유지한다 (번역 여부가 세션 시작 때 정해짐)
	if (!data->captioning)
		data->display_mode = cfg.display_mode;

	std::lock_guard<std::mutex> lock(data->style_mutex);
	text_style &st = data->style;
	obs_data_t *font_obj = obs_data_get_obj(settings, "font");
	if (font_obj) {
		st.font_face = obs_data_get_string(font_obj, "face");
		st.font_style = obs_data_get_string(font_obj, "style");
		st.font_size = (int)obs_data_get_int(font_obj, "size");
		st.font_flags = (int)obs_data_get_int(font_obj, "flags");
		obs_data_release(font_obj);
	}
	st.color1 = (uint32_t)obs_data_get_int(settings, "color1");
	st.color2 = (uint32_t)obs_data_get_int(settings, "color2");
	st.outline = obs_data_get_bool(settings, "outline");
	st.drop_shadow = obs_data_get_bool(settings, "drop_shadow");
	st.custom_width = (int)obs_data_get_int(settings, "custom_width");
	st.word_wrap = obs_data_get_bool(settings, "word_wrap");
}

static void reload_settings(speechmatics_caption_data *data)
{
	obs_data_t *settings = obs_source_get_settings(data->source);
	load_settings_into_data(data, settings);
	obs_data_release(settings);
}

// 오류로 멈춘 상태는 화면에 문구만 남은 것이므로 꺼진 것으로 본다
static bool is_running(const speechmatics_caption_data *data)
{
	return data->captioning && !data->fatal_error;
}

// Start/Stop 토글 (control_mutex 보유 상태에서 호출)
static void toggle_captioning(speechmatics_caption_data *data)
{
	reload_settings(data);
	if (is_running(data)) {
		stop_captioning(data);
		data->display_mode = data->settings.display_mode; // 진행 중에 바꾼 모드 반영
	} else {
		start_captioning(data);
	}
}

// ─── 핫키: Start/Stop Caption 토글 ───
static void hotkey_toggle_caption(void *private_data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;
	auto *data = static_cast<speechmatics_caption_data *>(private_data);
	std::lock_guard<std::mutex> lock(data->control_mutex);
	toggle_captioning(data);
}

// ─── 콜백 함수들 ───

static const char *speechmatics_caption_get_name(void *)
{
	return "Speechmatics Captions";
}

static obs_source_t *create_text_source(const char *name, const char *text)
{
#ifdef _WIN32
	const char *id = "text_gdiplus";
#else
	const char *id = "text_ft2_source_v2";
#endif
	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, "text", text);
	obs_source_t *source = obs_source_create_private(id, name, settings);
	obs_data_release(settings);
	return source;
}

static void *speechmatics_caption_create(obs_data_t *settings, obs_source_t *source)
{
	auto *data = new speechmatics_caption_data();
	data->source = source;
	load_settings_into_data(data, settings);

	data->text_source = create_text_source("speechmatics_text", "Speechmatics Captions Ready!");
	data->text_source_trans = create_text_source("speechmatics_text_trans", "");

	data->hotkey_id = obs_hotkey_register_source(source, "speechmatics_toggle_caption",
						     "Toggle Speechmatics Captions", hotkey_toggle_caption, data);

	obs_log(LOG_INFO, "caption source created");
	return data;
}

static void speechmatics_caption_destroy(void *private_data)
{
	auto *data = static_cast<speechmatics_caption_data *>(private_data);
	// 핫키를 먼저 해제해 정리 중에 콜백이 들어오지 않게 한다
	if (data->hotkey_id != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(data->hotkey_id);
	{
		std::lock_guard<std::mutex> lock(data->control_mutex);
		stop_captioning(data);
		stop_test_connection(data);
	}
	if (data->text_source)
		obs_source_release(data->text_source);
	if (data->text_source_trans)
		obs_source_release(data->text_source_trans);
	delete data;
}

static void speechmatics_caption_update(void *private_data, obs_data_t *settings)
{
	auto *data = static_cast<speechmatics_caption_data *>(private_data);
	std::lock_guard<std::mutex> lock(data->control_mutex);

	load_settings_into_data(data, settings);

	if (!data->captioning && !data->test_running) {
		update_text_display(data, data->settings.api_key.empty() ? "[Set API Key in Properties]"
									 : "Speechmatics Captions Ready!");
	}
}

// ─── 버튼 콜백들 ───
static bool on_test_clicked(obs_properties_t *, obs_property_t *, void *private_data)
{
	auto *data = static_cast<speechmatics_caption_data *>(private_data);
	std::lock_guard<std::mutex> lock(data->control_mutex);

	if (is_running(data)) {
		obs_log(LOG_INFO, "Test connection ignored: captioning is running");
		return false;
	}
	stop_captioning(data); // 오류로 멈춘 세션이 남아 있으면 정리
	reload_settings(data);
	test_connection(data);
	return false;
}

static bool on_start_stop_clicked(obs_properties_t *, obs_property_t *property, void *private_data)
{
	auto *data = static_cast<speechmatics_caption_data *>(private_data);
	std::lock_guard<std::mutex> lock(data->control_mutex);

	toggle_captioning(data);
	obs_property_set_description(property, is_running(data) ? "Stop Caption" : "Start Caption");
	return true;
}

// ─── 오디오 소스 열거 ───
static bool enum_audio_sources(void *param, obs_source_t *source)
{
	auto *list = static_cast<obs_property_t *>(param);
	uint32_t flags = obs_source_get_output_flags(source);
	if (flags & OBS_SOURCE_AUDIO) {
		const char *name = obs_source_get_name(source);
		if (name && strlen(name) > 0)
			obs_property_list_add_string(list, name, name);
	}
	return true;
}

// Properties UI
static obs_properties_t *speechmatics_caption_get_properties(void *private_data)
{
	auto *data = static_cast<speechmatics_caption_data *>(private_data);
	obs_properties_t *props = obs_properties_create();

	// API Key
	obs_property_t *p_api =
		obs_properties_add_text(props, "api_key", "Speechmatics API Key", OBS_TEXT_PASSWORD);
	obs_property_set_long_description(
		p_api,
		"Your Speechmatics API key.\n"
		"Get one at https://portal.speechmatics.com → API Keys.\n"
		"The free tier includes monthly real-time minutes; paid plans unlock higher usage.");

	// 오디오 소스 선택
	obs_property_t *audio_list =
		obs_properties_add_list(props, "audio_source", "Audio Source", OBS_COMBO_TYPE_LIST,
					OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(audio_list, "(Select audio source)", "");
	obs_enum_sources(enum_audio_sources, audio_list);
	obs_property_set_long_description(
		audio_list,
		"OBS audio source to transcribe (microphone, desktop audio, media source, etc.).\n"
		"The source must be active in your current scene collection.\n"
		"Audio is resampled to 16 kHz mono PCM16 and streamed to\n"
		"Speechmatics over WebSocket.");

	// 언어 선택
	obs_property_t *lang =
		obs_properties_add_list(props, "language", "Language", OBS_COMBO_TYPE_LIST,
					OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(lang, "Korean", "ko");
	obs_property_list_add_string(lang, "English", "en");
	obs_property_list_add_string(lang, "Japanese", "ja");
	obs_property_list_add_string(lang, "Chinese (Mandarin)", "cmn");
	obs_property_list_add_string(lang, "Spanish", "es");
	obs_property_list_add_string(lang, "French", "fr");
	obs_property_list_add_string(lang, "German", "de");
	obs_property_set_long_description(
		lang,
		"Source language for transcription.\n"
		"Speechmatics uses ISO 639 codes — note that Mandarin Chinese is 'cmn' (not 'zh').\n"
		"Setting the correct language is critical: Speechmatics RT does not auto-detect.");

	// 표시 모드 (Original / Translation / Both)
	obs_property_t *mode =
		obs_properties_add_list(props, "display_mode", "Display Mode", OBS_COMBO_TYPE_LIST,
					OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(mode, "Original", "original");
	obs_property_list_add_string(mode, "Translation", "translation");
	obs_property_list_add_string(mode, "Both (Original + Translation)", "both");
	obs_property_set_long_description(
		mode,
		"How captions are displayed:\n"
		"• Original: Show only the source-language transcript.\n"
		"• Translation: Show only the translated text.\n"
		"• Both: Show original (top) and translation (bottom) stacked vertically.\n"
		"\n"
		"Note: Translation and Both modes use extra API quota.");
	obs_property_set_modified_callback(mode, [](obs_properties_t *ps, obs_property_t *,
						    obs_data_t *s) -> bool {
		const char *dm = obs_data_get_string(s, "display_mode");
		bool needs_trans = dm && strcmp(dm, "original") != 0;
		obs_property_set_visible(obs_properties_get(ps, "target_lang"), needs_trans);
		return true;
	});

	obs_property_t *target =
		obs_properties_add_list(props, "target_lang", "Translate To", OBS_COMBO_TYPE_LIST,
					OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(target, "English", "en");
	obs_property_list_add_string(target, "Korean", "ko");
	obs_property_list_add_string(target, "Japanese", "ja");
	obs_property_list_add_string(target, "Chinese (Mandarin)", "cmn");
	obs_property_list_add_string(target, "Spanish", "es");
	obs_property_list_add_string(target, "French", "fr");
	obs_property_list_add_string(target, "German", "de");
	obs_property_set_long_description(
		target,
		"Target language for translation.\n"
		"Speechmatics translates to and from English only, so either Language or\n"
		"Translate To must be English (e.g. Korean → English, English → Japanese).");

	// 초기 가시성: display_mode가 "original"이 아닐 때 target_lang 표시
	if (data) {
		obs_property_set_visible(target, data->display_mode != DISPLAY_ORIGINAL);
	}

	// ─── Utterance Detection ───

	obs_property_t *p_eou = obs_properties_add_float(
		props, "eou_silence", "End-of-Utterance Silence (sec)", 0.0, 2.0, 0.1);
	obs_property_set_long_description(
		p_eou,
		"Silence duration (seconds) that triggers end of utterance.\n"
		"0 = disabled (API default segmentation).\n"
		"\n"
		"Recommended:\n"
		"• 0.5-0.8s: Voice AI, live captions — responsive segment breaks\n"
		"• 0.8-1.2s: Dictation — segments at sentence boundaries\n"
		"\n"
		"Range: 0-2.0 seconds (Speechmatics RT API limit).");

	obs_property_t *p_hold = obs_properties_add_float(props, "caption_hold", "Caption Hold After Speech (sec)", 0.0,
							  15.0, 0.5);
	obs_property_set_long_description(
		p_hold,
		"How long the last caption stays on screen after you stop speaking.\n"
		"A new utterance replaces it immediately.\n"
		"0 = keep it until the next utterance.");

	// ─── 텍스트 스타일 ───

	// 폰트 선택 (시스템 폰트 다이얼로그)
	obs_property_t *p_font = obs_properties_add_font(props, "font", "Font");
	obs_property_set_long_description(
		p_font,
		"System font picker for the caption text.\n"
		"For CJK languages, choose a font that includes the needed glyphs\n"
		"(e.g. Apple SD Gothic Neo on macOS, Malgun Gothic on Windows,\n"
		"Noto Sans CJK on Linux).");

	// 텍스트 색상
	obs_property_t *p_color1 = obs_properties_add_color(props, "color1", "Text Color");
	obs_property_set_long_description(p_color1, "Primary text color for captions.");

	obs_property_t *p_color2 =
		obs_properties_add_color(props, "color2", "Text Color 2 (Gradient)");
	obs_property_set_long_description(
		p_color2,
		"Secondary color used for a vertical gradient (macOS/Linux FreeType renderer only).\n"
		"Set to the same value as Text Color for a solid fill.\n"
		"Ignored on Windows (GDI+ renderer does not support gradients).");

	// 텍스트 효과
	obs_property_t *p_outline = obs_properties_add_bool(props, "outline", "Outline");
	obs_property_set_long_description(
		p_outline,
		"Draws a black outline around each glyph for readability over busy backgrounds.\n"
		"Strongly recommended for streaming over gameplay or video footage.");

	obs_property_t *p_shadow = obs_properties_add_bool(props, "drop_shadow", "Drop Shadow");
	obs_property_set_long_description(
		p_shadow,
		"Adds a drop shadow behind the text for extra contrast.\n"
		"Can be combined with Outline. Windows GDI+ renderer ignores this option.");

	// 텍스트 레이아웃
	obs_property_t *p_width = obs_properties_add_int(
		props, "custom_width", "Custom Text Width (0=auto)", 0, 4096, 1);
	obs_property_set_long_description(
		p_width,
		"Maximum width of the text box in pixels (0 = auto-size to text).\n"
		"Set to your stream width (e.g. 1920) and enable Word Wrap to keep\n"
		"long captions from extending off-screen.");

	obs_property_t *p_wrap = obs_properties_add_bool(props, "word_wrap", "Word Wrap");
	obs_property_set_long_description(
		p_wrap,
		"Wraps long caption lines to the next row when they exceed Custom Text Width.\n"
		"Requires Custom Text Width > 0 to take effect.");

	// 버튼들
	obs_properties_add_button(props, "test_connection", "Test Connection", on_test_clicked);

	const char *btn_text = (data && is_running(data)) ? "Stop Caption" : "Start Caption";
	obs_properties_add_button(props, "start_stop", btn_text, on_start_stop_clicked);

	return props;
}

static void speechmatics_caption_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "api_key", "");
	obs_data_set_default_string(settings, "language", "ko");
	obs_data_set_default_string(settings, "audio_source", "");
	obs_data_set_default_string(settings, "display_mode", "original");
	obs_data_set_default_string(settings, "target_lang", "en");
	obs_data_set_default_double(settings, "eou_silence", 0.5);
	obs_data_set_default_double(settings, "caption_hold", 4.0);

	// 폰트 기본값 (obs_data_t 오브젝트)
	obs_data_t *font_obj = obs_data_create();
#if defined(_WIN32)
	obs_data_set_default_string(font_obj, "face", "Malgun Gothic");
#elif defined(__APPLE__)
	obs_data_set_default_string(font_obj, "face", "Apple SD Gothic Neo");
#else
	obs_data_set_default_string(font_obj, "face", "Noto Sans CJK KR");
#endif
	obs_data_set_default_string(font_obj, "style", "Regular");
	obs_data_set_default_int(font_obj, "size", 48);
	obs_data_set_default_int(font_obj, "flags", 0);
	obs_data_set_default_obj(settings, "font", font_obj);
	obs_data_release(font_obj);

	// 텍스트 스타일 기본값
	obs_data_set_default_int(settings, "color1", 0xFFFFFFFF);
	obs_data_set_default_int(settings, "color2", 0xFFFFFFFF);
	obs_data_set_default_bool(settings, "outline", false);
	obs_data_set_default_bool(settings, "drop_shadow", false);
	obs_data_set_default_int(settings, "custom_width", 0);
	obs_data_set_default_bool(settings, "word_wrap", false);
}

static uint32_t speechmatics_caption_get_width(void *private_data)
{
	auto *data = static_cast<speechmatics_caption_data *>(private_data);
	uint32_t w1 = data->text_source ? obs_source_get_width(data->text_source) : 0;
	if (data->display_mode == DISPLAY_BOTH && data->text_source_trans) {
		uint32_t w2 = obs_source_get_width(data->text_source_trans);
		return w1 > w2 ? w1 : w2;
	}
	return w1;
}

static uint32_t speechmatics_caption_get_height(void *private_data)
{
	auto *data = static_cast<speechmatics_caption_data *>(private_data);
	uint32_t h1 = data->text_source ? obs_source_get_height(data->text_source) : 0;
	if (data->display_mode == DISPLAY_BOTH && data->text_source_trans) {
		uint32_t h2 = obs_source_get_height(data->text_source_trans);
		return h1 + h2;
	}
	return h1;
}

static void speechmatics_caption_video_render(void *private_data, gs_effect_t *)
{
	auto *data = static_cast<speechmatics_caption_data *>(private_data);
	if (data->text_source)
		obs_source_video_render(data->text_source);
	if (data->display_mode == DISPLAY_BOTH && data->text_source_trans) {
		uint32_t h1 = data->text_source ? obs_source_get_height(data->text_source) : 0;
		gs_matrix_push();
		gs_matrix_translate3f(0.0f, (float)h1, 0.0f);
		obs_source_video_render(data->text_source_trans);
		gs_matrix_pop();
	}
}

// ─── 소스 등록 ───
static obs_source_info speechmatics_caption_source_info = {};

bool obs_module_load(void)
{
	speechmatics_caption_source_info.id = "speechmatics_caption";
	speechmatics_caption_source_info.type = OBS_SOURCE_TYPE_INPUT;
	speechmatics_caption_source_info.output_flags = OBS_SOURCE_VIDEO;
	speechmatics_caption_source_info.get_name = speechmatics_caption_get_name;
	speechmatics_caption_source_info.create = speechmatics_caption_create;
	speechmatics_caption_source_info.destroy = speechmatics_caption_destroy;
	speechmatics_caption_source_info.update = speechmatics_caption_update;
	speechmatics_caption_source_info.get_properties = speechmatics_caption_get_properties;
	speechmatics_caption_source_info.get_defaults = speechmatics_caption_get_defaults;
	speechmatics_caption_source_info.get_width = speechmatics_caption_get_width;
	speechmatics_caption_source_info.get_height = speechmatics_caption_get_height;
	speechmatics_caption_source_info.video_render = speechmatics_caption_video_render;

	obs_register_source(&speechmatics_caption_source_info);

	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	obs_log(LOG_INFO, "plugin unloaded");
}
