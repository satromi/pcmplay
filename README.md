# PCM Player

超漢字／B-right/V（BTRON）向けの音楽プレーヤ実身アプリ。

## □概要

es1371sndサウンドドライバの「サウンド」デバイスへ48kHz/16bit/stereoでPCMを出力し、WAVとMP3を再生する。音声実身をウインドウにドラッグ＆ドロップするか、仮身一覧（キャビネット）で実身を開いて、中に音声ファイルの実身を入れて保存、PCM Playerを実行すると、中の仮身をプレイリストとして全曲再生する。

## □機能

- 対応形式はWAVとMP3（minimp3.hがあるとき）。ドライバの48kHz/16bit/stereoにリサンプルして再生。
- 原紙（キャビネット）型アプリ。キャビネットを実行すると中の仮身/LINKをプレイリストにして自動送りで全曲再生。仮身一覧としても開ける。
- プレイリスト子ウインドウに「曲順: 曲名 : 歌手名」を一覧表示。行クリックでその曲へジャンプ。曲名と歌手名はID3v2（TIT2/TPE1、ASCII）から取得。
- 右クリックメニューは終了／再生／一時停止・解除／停止／前へ／次へ／Seek／リピート（全曲・一曲・オフ）／ボリューム（0-10）。
- Ctrlショートカットは^E終了、^P再生、^S停止、^B前へ、^N次へ。
- シークスライダのクリックとドラッグでクリップ内をシーク。経過／総時間をMM:SS表示。
- 仮身一覧内のZIP実身の音声（.mp3/.wav/.pcm）を各1曲として展開（minizがあるとき）。アーカイブ全体をメモリに載せず、再生する曲だけ都度展開。

## □構成

| ファイル | 内容 | 由来／ライセンス |
| --- | --- | --- |
| pcmplay.c | 本体 | 本プロジェクト（Apache-2.0） |
| pcmplay.f | databox図形（アプリ図形＋実行機能付箋） | 本プロジェクト（Apache-2.0） |
| vlist.f | 仮身一覧 実行機能付箋 図形 | 本プロジェクト（Apache-2.0） |
| build-pcmplay.sh | ビルドスクリプト | 本プロジェクト（Apache-2.0） |
| minimp3.h | MP3デコーダ | [lieff/minimp3](https://github.com/lieff/minimp3)／CC0 |
| miniz.c、miniz.h | ZIP読取＋inflate | [richgel999/miniz](https://github.com/richgel999/miniz)／MIT |
| miniz_LICENSE、miniz_readme.md | miniz付属文書 | MIT |
| pcmplay.bz | ビルド済みアプリ（超漢字へ登録して実行） | — |

## □ビルド

BTRONアプリ用のbrightv／超漢字（B-right/V）SDKツールチェーンが必要。本リポジトリには含まない。build-pcmplay.shは以下を行う。

- pcmplay.c（＋minimp3.h、あればminiz.c）をBTRON向けにコンパイル（minimp3.hがあれば-DHAVE_MINIMP3、minizがあれば-DHAVE_MINIZ）。
- databoxで図形を生成し、原紙（キャビネット）構造つきのpcmplay.bzをmkbtfでパッケージング。
- pcmplay.bzを配置。

minimp3.hとminizが無い場合は、それぞれWAVのみ、ZIP無効でビルドできる。スクリプト冒頭のパス（ソース位置、ツールチェーン、出力先）は環境に合わせて調整する。

## □動作環境

- 超漢字／B-right/V（i386）
- サウンドドライバes1371snd（「サウンド」デバイスを供給。別プロジェクト）

## □ライセンス

- 本体コードはApache License 2.0（LICENSE）。Copyright 2026 satromi。
- 同梱する第三者コンポーネント（minimp3はCC0、minizはMIT）の表示はNOTICEとTHIRD-PARTY-NOTICES.mdを参照。
- 実験的な自製AAC-LCデコーダ（aac/）はライセンス上の都合で本リポジトリには含めない。公開版はWAVとMP3のみ再生する。
