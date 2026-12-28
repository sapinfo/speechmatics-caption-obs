# CLAUDE.md — Speechmatics Captions for OBS

## Project Overview

OBS Studio plugin for real-time speech-to-text captions using Speechmatics RT WebSocket API.
Single-file C++ plugin (`src/plugin-main.cpp`) with CMake build system.

## Build Commands

```bash
# macOS (local)
cmake --preset macos
cmake --build --preset macos

# Install to OBS
cp -R build_macos/RelWithDebInfo/speechmatics-caption-obs.plugin \
  ~/Library/Application\ Support/obs-studio/plugins/
```

## 시험이 끝나면 OBS에서 플러그인을 제거한다

David는 이 플러그인을 실제로 쓰지 않는다(David, 2026-12-27: "모든테스트가 끝나면 플러그인은 obs에서 제거할것. 실제 사용하지 않아요"). OBS 설치는 시험용이다.

- 모든 시험이 끝나면 `~/Library/Application Support/obs-studio/plugins/speechmatics-caption-obs.plugin`을 제거하고, 제거한 것을 보고한다.
- 지우는 것은 이 플러그인 하나뿐이다. 같은 폴더의 다른 플러그인(Soniox, ElevenLabs, Deepgram 등)은 건드리지 않는다.

## Key Architecture

- Single source file: `src/plugin-main.cpp`
- WebSocket client: IXWebSocket (via CMake FetchContent)
- JSON parsing: nlohmann/json (via CMake FetchContent)
- TLS: mbedTLS from obs-deps on macOS (`@rpath` dylib shipped in OBS.app) and Windows (static), distro OpenSSL on Linux. Never link Homebrew OpenSSL: releases ≤0.3.1 did and stopped loading when Homebrew dropped `openssl@3`. mbedTLS can't read the macOS trust store, so keychain roots are passed as an in-memory PEM CA
- Audio: OBS project format → pcm_s16le 16kHz mono via `audio_resampler`
- Dual text sources: `text_source` (원문) + `text_source_trans` (번역용, Both 모드)

## Speechmatics RT API Protocol

1. Connect to `wss://eu.rt.speechmatics.com/v2` with `Authorization: Bearer` header
2. Send `StartRecognition` JSON → wait for `RecognitionStarted`
3. Stream binary PCM audio → receive `AddPartialTranscript` / `AddTranscript`
4. Translation: `AddPartialTranslation` / `AddTranslation` (separate messages)
5. `EndOfUtterance` — utterance boundary detected, next text starts a new line
6. Stop: send `EndOfStream` with `last_seq_no` (= number of audio messages sent on this connection) → receive `EndOfTranscript`
7. No audio for 1 hour, or no audio/ping for 3 minutes → server closes (1008). Plugin pings every 30s
8. `operating_point` is deprecated in favor of `model` but still accepted; switch only after checking against the live API

### Display modes (v0.3.0)
- **Original**: 원문만 표시 (text_source)
- **Translation**: 번역만 표시 (text_source)
- **Both**: 원문(상단) + 번역(하단) 수직 스택 (text_source + text_source_trans)

### Translation response format differs from transcription:
- Transcription: `results[].alternatives[].content`
- Translation: `results[].content` (no alternatives nesting)
- Join words with `language_pack_info.word_delimiter` (empty for ja/cmn) and honor `attaches_to` for punctuation, also across messages
- Translation works only to/from English; other pairs get a `unsupported_translation_pair` Warning, which is shown on screen

### End-of-utterance detection (in `transcription_config.conversation_config`)
- `end_of_utterance_silence_trigger` (float, 0-2.0): Silence (sec) that finalizes an utterance
- **MUST be inside `conversation_config`**, not `transcription_config` root
- Recommended: 0.5-0.8s for live captions, 0.8-1.2s for dictation
- API sends `EndOfUtterance` message when silence threshold is met

### Text accumulation strategy
- `AddTranscript` fragments are accumulated (API sends word-level finals, not sentences), capped at 200 characters
- `EndOfUtterance` starts a new line; the finished caption stays for `caption_hold` seconds (default 4, 0 = until next utterance)
- Translations can arrive after `EndOfUtterance` or even after the next utterance starts, so they are matched to utterances by `start_time`, not arrival order
- Audio gap ≥1s mid-utterance (mute, stopped media) → send one `ForceEndOfUtterance`, since the server detects silence only while audio flows

### Error handling
- IXWebSocket auto-reconnect is off (its first retry after a close is immediate and ignores the error type). The tick thread reconnects: network failures from 3s, server rejections from 5s, doubling up to 30s
- Fatal (stop, keep the error text): bad key/config/protocol, `timelimit_exceeded`, close codes 1003/4001/4003/4004/4006, or 5+ server rejections in a row without a final transcript
- Retried: `quota_exceeded` (means too many concurrent sessions), `job_error`, idle/session timeouts, 1011

### Threading
- `control_mutex` serializes start/stop/test/update/destroy. WebSocket callbacks read only the `session` snapshot, never `settings`
- Stop order: remove audio callback → join tick thread → destroy websocket
- Never call `ix::WebSocket::stop()` from its own callback (self-join → abort); use non-blocking `close()`

### Test connection
- Uses its own `test_websocket` and is ignored while captioning
- Sends the real session config; on `RecognitionStarted` immediately sends `EndOfStream` so no quota is used

## Tests

Integration tests run the real plugin source on the installed OBS's libobs against a local mock server (no API key, no network, no OBS window):

```bash
cmake --preset macos -DENABLE_TESTS=ON
cmake --build build_macos --config RelWithDebInfo --target plugin_test
ctest --test-dir build_macos -C RelWithDebInfo -j 20 --output-on-failure
```

## Language Codes

Standard ISO 639 except: Chinese = `cmn` (not `zh`)

## Release (manual)

GitHub Actions is **disabled for the whole repository** (David, 2026-12-27) — don't re-enable it without asking. The workflow files are kept but never run. Build and upload by hand:

```bash
# 1. bump "version" in buildspec.json, commit
# 2. build each architecture (macos-ci = arm64, macos-ci-x86_64 = Intel)
BUILD=$(date +%Y%m%d%H%M)   # must exceed the last release; 0.3.1 used 24721696996, so never use the local counter
cmake --preset macos-ci -B build_release_arm64 -DENABLE_CCACHE=OFF -DPLUGIN_BUILD_NUMBER=$BUILD
cmake --build build_release_arm64 --config Release --target speechmatics-caption-obs
cmake --install build_release_arm64 --config Release --prefix <stage>   # creates <stage>/speechmatics-caption-obs.pkg
# 3. rename to speechmatics-caption-obs-x.y.z-macos-{arm64,x86_64}.pkg, check version, build number and otool -L
# 4. git tag x.y.z && git push origin x.y.z, then gh release create x.y.z <pkgs>
```

- The `.pkg` files are unsigned (no Developer ID certificate), so Gatekeeper asks users to allow them in System Settings
- Windows (`.zip`) and Ubuntu (`.deb`) must be built on those platforms; 0.3.1 is the last release that has them

## OBS Plugin UI Notes

### Button text toggle pattern
`obs_properties_add_button()` callback에서 버튼 텍스트 변경 시:
- `obs_property_set_description(property, "new text")` 사용 (콜백 내에서 직접)
- `return true` → `RefreshProperties()` 호출 → 변경된 description 반영
- `get_properties()`는 호출되지 않음 (`ReloadProperties()`만 호출함)

### Text style properties
`update_source_text()`에서 플랫폼별 텍스트 속성 전달:
- macOS (`text_ft2_source_v2`): `color1`, `color2`, `outline`, `drop_shadow`, `custom_width`, `word_wrap`
- Windows (`text_gdiplus`): `color`, `opacity`, `outline`(+size/color/opacity), `extents`(+cx/cy/wrap)
- 폰트: `obs_properties_add_font` → `obs_data_get_obj(settings, "font")` 오브젝트로 읽기

### Tooltips
모든 properties에 `obs_property_set_long_description(p, "...")` 적용. 마우스 호버 시 표시.
시나리오별 권장값 포함이 표준 패턴 (ElevenLabs/Speechmatics 두 프로젝트 동일).

### Current version: 0.4.0

## Related Project

Sister project: SonioxCaptionPlugIn (same architecture, Soniox API) — check it for fixes that also apply here
Located at: ~/Documents/SonioxCaptionPlugIn
GitHub: github.com/sapinfo/soniox-caption-obs (this repo: github.com/sapinfo/speechmatics-caption-obs)
