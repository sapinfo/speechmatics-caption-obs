# Speechmatics Captions for OBS

**English** | [한국어](README.md)

**Real-time speech-to-text captions + translation** for OBS Studio using the [Speechmatics](https://www.speechmatics.com/) RT API.
Speak in any language and see both the original captions and translated subtitles displayed simultaneously.

---

## What is Speechmatics?

[Speechmatics](https://www.speechmatics.com/) is a leading real-time speech-to-text (STT) API provider.

- **50+ languages supported**: Korean, English, Japanese, Chinese, Spanish, French, German, and more
- **High accuracy**: Enhanced model delivers best-in-class recognition
- **Real-time translation**: Simultaneous multi-language translation

## Features

- **Real-time speech-to-text** (Speechmatics RT Enhanced model)
- **Real-time translation** — translated subtitles appear alongside original captions instantly (between English and another language, e.g. KO↔EN, EN↔JA)
- **Utterance-based captions** — adjustable end-of-speech silence and caption hold time
- **Text style customization** — font, color, outline, drop shadow, width, word wrap
- **Detailed tooltips on every property** — hover for recommended values per scenario
- Hotkey support (start/stop without opening Properties)
- Auto-reconnect on disconnect
- CJK font support

## Free Plan

Speechmatics offers a generous free tier — **no credit card required**.

| Feature | Free Allowance |
|---------|---------------|
| Real-time STT | **8 hours (480 min) per month** |
| Concurrent sessions | Up to 2 |
| Languages | 55+ |
| Real-time translation | Supported |

> The free plan is more than enough for personal streaming or small broadcasts.

## Quick Start

### 1. Get Speechmatics API Key

Sign up at [speechmatics.com](https://www.speechmatics.com/) and get your API key. (No credit card required)

### 2. Download

[**Download Latest Release**](../../releases/latest)

| Platform | File |
|----------|------|
| macOS (Apple Silicon) | `speechmatics-caption-obs-x.x.x-macos-arm64.pkg` |
| macOS (Intel) | `speechmatics-caption-obs-x.x.x-macos-x86_64.pkg` |
| Windows | `speechmatics-caption-obs-x.x.x-windows-x64.zip` |
| Linux (Ubuntu) | `speechmatics-caption-obs-x.x.x-x86_64-linux-gnu.deb` |

> For Windows and Linux, the latest files are in [0.3.1](../../releases/tag/0.3.1).

### 3. Install

<details>
<summary><b>macOS</b></summary>

1. Download and run the `.pkg` for your Mac
2. Restart OBS Studio

**Uninstall:** In OBS, go to **File** → **Show Settings Folder** → **plugins** folder → delete `speechmatics-caption-obs.plugin`
</details>

<details>
<summary><b>Windows</b></summary>

1. Quit OBS Studio
2. Download and unzip `speechmatics-caption-obs-x.x.x-windows-x64.zip`
3. Copy the extracted `speechmatics-caption-obs` folder into (create it if missing):
   ```
   C:\ProgramData\obs-studio\plugins\
   ```
   Resulting layout:
   ```
   C:\ProgramData\obs-studio\plugins\speechmatics-caption-obs\bin\64bit\speechmatics-caption-obs.dll
   C:\ProgramData\obs-studio\plugins\speechmatics-caption-obs\data\locale\en-US.ini
   ```
   > `ProgramData` is hidden — type `C:\ProgramData` directly into the Explorer address bar.
4. Start OBS Studio — **Speechmatics Captions** should appear in the Sources **+** list

**Uninstall:** delete `C:\ProgramData\obs-studio\plugins\speechmatics-caption-obs`
</details>

<details>
<summary><b>Linux (Ubuntu)</b></summary>

```bash
sudo dpkg -i speechmatics-caption-obs-x.x.x-x86_64-linux-gnu.deb
```

Or manually copy to `~/.config/obs-studio/plugins/speechmatics-caption-obs/`
</details>

### 4. Usage

1. In OBS, click **+** in Sources → select **Speechmatics Captions**
2. Right-click the source → **Properties**:
   - Enter your **Speechmatics API Key**
   - Select **Audio Source** (e.g., Mic/Aux)
   - Choose **Language**
   - (Optional) Set **Display Mode** to Translation or Both, then choose **Translate To**
     (Speechmatics translates to and from English only; Korean → Japanese, for example, is not available)
3. Click **Start Caption**
4. Speak into your microphone — captions appear in real-time!

> Hover over any property to see a detailed tooltip with recommended values and use cases.

### Caption Timing

| Property | Range | Default | Description |
|----------|-------|---------|-------------|
| **End-of-Utterance Silence** | 0.0 ~ 2.0s | 0.5 | Silence that ends an utterance. 0 turns it off |
| **Caption Hold After Speech** | 0.0 ~ 15.0s | 4.0 | How long the caption stays after you stop speaking. New speech replaces it at once. 0 keeps it until the next utterance |

- **Live captions, conversation**: End-of-Utterance `0.5~0.8s`
- **Lectures, sermons**: End-of-Utterance `0.8~1.2s`

### Hotkey

Assign a hotkey in **OBS Settings → Hotkeys → Toggle Speechmatics Captions** to start/stop without opening Properties.

---

## Build from Source

<details>
<summary>Expand</summary>

### Prerequisites

- CMake 3.28+
- Xcode 16+ (macOS) / Visual Studio 2022 (Windows) / GCC 12+ (Linux)
- OpenSSL development package (Linux only; macOS and Windows use the mbedTLS bundled with OBS)

### macOS

```bash
cmake --preset macos
cmake --build --preset macos
# Output: build_macos/RelWithDebInfo/speechmatics-caption-obs.plugin
```

### Windows

```bash
cmake --preset windows-x64
cmake --build --preset windows-x64
```

### Linux

```bash
cmake --preset ubuntu-x86_64
cmake --build --preset ubuntu-x86_64
```

All dependencies (IXWebSocket, nlohmann/json, OBS SDK) are automatically downloaded via CMake FetchContent.

</details>

## Support

If you find this project helpful, buy me a coffee!

[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/inseokko)

## License

GPL-2.0 - see [LICENSE](LICENSE)
