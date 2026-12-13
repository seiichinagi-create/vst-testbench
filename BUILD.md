# VST TestBench — ビルド & 使い方

Cubaseの重さに耐えられない、VSTを1個だけ通して素早く音を確認するための**軽量VST3ホスト（テストベンチ）**。
JUCE 8.0.13 スタンダードアロンアプリ。

## 目的（何をするソフトか）
DAWの重い機能を捨て、「MIDIスイッチング」＋「VST再生」だけをやる。

## v0.2.0〜: ソース段3系統 + PRE-RENDERモード
- **ソース段をコンボで3切替**: ①Live入力(下図の実機経路) ②VSTiプレイバック(MIDI in→VSTi→FX)
  ③音楽ファイルプレイヤー(Play/Pause/Stop/Loop/シーク。WAV/FLAC/MP3/OGGネイティブ、
  m4a/AAC/OPUS等はffmpegフォールバックで`work\<起動ごとのフォルダ>\decode_cache_NNNN.wav`に変換)
- **PRE-RENDERモード**(ファイル→FX経路限定): FXのオフライン複製でファイル全体をRAMに
  先行レンダリングし、再生はキャッシュを流すだけにする。リアルタイム制約を捨てて
  重い処理を大メモリブロック単位で回す設計。**思想と進化の記録は [docs/PRERENDER.md](docs/PRERENDER.md)**
- **Auto backend (v0.7.0)**: ソースモード連動でオーディオバックエンドを自動切替 —
  ファイル再生=WASAPI(レイテンシー無関係・ASIOドライバをホットパスから外す)/
  Live・VSTi=ASIO。各バックエンドのデバイス設定は個別スナップショット保存
  (`audio_settings_ASIO.xml` / `audio_settings_Windows_Audio.xml`)で往復しても崩れない
- **GPU FX (v0.8.x)**: gpufx常駐ワーカー(TCP)でファイルをGPU異世界化→世代ファイルを
  位置保持ホットスワップ。describeスキーマからパラメータUIを動的生成
- **MIDIバウンス (v0.9.0 / Phase C)**: **Open MIDI file...** でMIDIファイルをロード済みVSTiの
  オフライン複製(state同期・バイパスパラメータ0化)で実時間超バウンス→
  `midi_bounce_NNNN.wav`(世代番号付き)をファイルプレイヤーに載せる=
  **GPU FX / FXチェーン / PRE-RENDERが無改修で全部効く**。VSTiのノブを回すと
  600msデバウンスで再バウンス→再生位置保持でホットスワップ。
  ライブMIDI入力は対象外のまま(未来が未知=先行レンダリング不能)。
  テスト用MIDI: `assets/test_bounce.mid`(Cメジャーアルペジオ9秒)
- **MIDIテイク自動保存 (v0.9.1)**: **ドラレコ方式のMIDIキャプチャ**。MIDI入力を常時監視し、
  最初のノートオンでテイク開始→**10秒無入力(鍵盤保持なし)で自動クローズ→
  `<exe横>\MIDI\rec_YYYYMMDD_HHMMSS.mid` に保存**(120bpm/960tpq固定グリッド)。
  アーム/停止操作なし=弾いたものは失われない。ノートオン3個未満の誤タッチテイクは破棄。
  **Open MIDI file... も同じ `MIDI\` フォルダが起点=弾く→自動保存→バウンスが1フォルダで一周**。
  MIDI REC トグルで無効化可(録音中はボタンが `REC * N` 表示・OFF時は途中テイクを保存して閉じる)

```
音源(ギター等) ─▶ オーディオIF の入力ペア(既定 1/2) ─▶ VST ─▶ 出力
鍵盤 ─MIDI─▶ TestBench ─(任意: MIDI thru)─▶ 外部シンセ   / VSTi検査時は MIDI が VST にも入る
```

- **入力ペア・MIDI out・MIDI thru は前回の選択を記憶**(`%APPDATA%\VstTestBench\live_input_pair.txt` / `midi_out.txt` / `midi_thru.txt`)。
  何も保存されていなければ **入力 1/2・MIDI thru オフ・MIDI out なし**(特定の機器を前提にしない)。
  ★以前は reface CP 前提で「入力 3/4 固定・thru オン・名前に reface/cp を含む機器を自動選択」だった。reface を外したら入力に何も来ず、どのプラグインも無音に見えた(2026-10-04)
- 保存したオーディオ機器が開けないとき(抜いた等)は **Windows Audio の既定出力へ自動で切り替え**、状態欄に出す(黙って無音にしない)
- プラグイン未ロード時は **選んだ入力ペアをそのまま出力にモニター**（配線チェック用）
- **フォルダスキャンしない**。VSTはファイル指定で1個ずつ読み、`KnownPluginList` をXMLキャッシュ
  （プラグイン800個環境でも起動時スキャンゼロ）

## 依存
- **JUCE**: `C:/JUCE`（8.0.13）
- **ASIO SDK**: `C:/SDKs/ASIOSDK`（`common/iasiodrv.h` の存在で自動有効化）
  - なければ WASAPI/DirectSound にフォールバック（CMakeが警告を出す）

## ビルド
```powershell
cmake -S C:\dev\vst-testbench -B C:\dev\vst-testbench\build -G "Visual Studio 17 2022" -A x64
cmake --build C:\dev\vst-testbench\build --config Release
```
出力: `C:\dev\vst-testbench\build\VstTestBench_artefacts\Release\VST TestBench.exe`

> 実行中は exe がロックされるため、再ビルド前にアプリを閉じること
> （`Get-Process -Name "VST TestBench" | Stop-Process -Force`）。

## 使い方
1. **Audio / MIDI Settings** → 使うオーディオIF(例: ASIO / Yamaha Steinberg USB ASIO (UR-RT2))
   → Active input channels で使う入力をチェック / MIDI Inputs で鍵盤を有効化
2. **Live input pair** = 音源をつないだ入力ペア(既定 1 / 2・選択は記憶)
3. 外部シンセを鳴らすときだけ **MIDI out** で機器を選び **MIDI thru** を ON(既定は OFF・選択は記憶)
4. **Load VST3 file...** で `.vst3` を1個選択（初期フォルダ `Common Files\VST3`）
   → 以後は **Recent plugins** からワンクリック（再スキャンなし）
5. **Open Plugin UI** / **Bypass** で素通し比較 / **Remove Plugin** で外す

## 設定の保存先
`%APPDATA%\VstTestBench\`
- `known_plugins.xml` — 読み込み済みプラグインのキャッシュ
- `audio_settings.xml` — オーディオ/MIDIデバイス設定
- `work\<起動ごとのフォルダ>\` — 変換した音声・GPU レンダー・バウンス・リグの作業ファイル。複数起動で混ざらないよう起動ごとに分け、終了時に消す(プラグインが落ちたリグのジョブは残す・古い残骸は2週間で消す)

## 構成
```
CMakeLists.txt          juce_add_gui_app + ASIO条件付き有効化 + VST3ホスト
assets/icon.png         タスクバー用「VT」アイコン（白タイル/黒枠/黒字）
Source/Main.cpp         JUCEApplication + DocumentWindow
Source/MainComponent.*  AudioProcessorGraph ホスト本体
```

## 実装メモ
- 中核は `juce::AudioProcessorGraph`（audioIn / audioOut / midiIn / plugin ノードを配線）
- MIDI thru(→外部シンセ)は `AudioDeviceManager` の MidiInputCallback で直接 `MidiOutput` に転送
- 同じMIDIを `AudioProcessorPlayer` 経由でグラフにも供給（VSTi検査対応）
- **JUCE 8.0.13 API変更**: `AudioPluginFormatManager::addDefaultFormats()` は削除
  → 自由関数 `juce::addDefaultFormatsToManager(mgr)` を使う
- プラグインエディタは `createEditorAndMakeActive()`、無ければ `GenericAudioProcessorEditor`
