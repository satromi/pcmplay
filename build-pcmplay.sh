#!/bin/bash
# =============================================================================
# build-pcmplay.sh -- "PCM Player" standalone BTRON audio player (pcmplay.bz).
# Same brightv toolchain as the emulator (see build-fcemu-btron.sh). No core --
# just the single BTRON frontend pcmplay.c (+ minimp3.h for MP3).
#   wsl.exe bash /mnt/c/home/pcmplay/build-pcmplay.sh
# NOTE: the ./aac/ AAC-LC decoder is NOT part of this build (kept separate for
# licensing). pcmplay builds WAV+MP3 only, exactly as before.
# =============================================================================
set -e
SRC=/mnt/c/home/pcmplay
WORK="$HOME/pcmplay_build"
CC="$HOME/btron-cc"
OPT="-O2"                                    # 最適化: 既定は無し(=-O0)。miniz inflate /
                                             # MP3 デコード / WAV リサンプルに効く。
APPINC="$HOME/btron-app-inc-utf8"
BVLIB=/usr/local/brightv/lib/i386e2
MKBTF=/usr/local/brightv/etc/mkbtf
DATABOX=/usr/local/brightv/etc/databox
STRIP=/usr/local/brightv/tool/gnu/i386-unknown-gnu/bin/strip
UPLOAD=/mnt/c/btron-desktop/upload

OUT="$WORK/pcmplay.out"
BZ="$WORK/pcmplay.bz"
FSN="$WORK/pcmplay.fsn"

mkdir -p "$WORK"
echo "== copy sources -> $WORK =="
cp "$SRC/pcmplay.c" "$WORK"/
[ -f "$SRC/pcmplay.f" ] && cp "$SRC/pcmplay.f" "$WORK"/
[ -f "$SRC/vlist.f" ]   && cp "$SRC/vlist.f"   "$WORK"/   # 仮身一覧 実行機能付箋(原紙用)
MP3FLAG=""
if [ -f "$SRC/minimp3.h" ]; then
  cp "$SRC/minimp3.h" "$WORK"/
  MP3FLAG="-DHAVE_MINIMP3"
  echo "   minimp3.h found -> MP3 enabled"
else
  echo "   minimp3.h not present -> WAV only (drop github.com/lieff/minimp3 minimp3.h here for MP3)"
fi
# miniz (MIT): optional ZIP support. When present, a ZIP real-object placed in the
# 仮身一覧 is decompressed in-memory at launch and its audio entries join the playlist.
# stdio/time/writing are compiled out (no file I/O on target); NDEBUG neutralises assert.
MINIZFLAG=""
MINIZOBJ=""
MINIZ_DEFS="-DMINIZ_NO_STDIO -DMINIZ_NO_TIME -DMINIZ_NO_ARCHIVE_WRITING_APIS -DNDEBUG"
if [ -f "$SRC/miniz.h" ] && [ -f "$SRC/miniz.c" ]; then
  cp "$SRC/miniz.h" "$SRC/miniz.c" "$WORK"/
  MINIZFLAG="-DHAVE_MINIZ $MINIZ_DEFS"
  MINIZOBJ="miniz.o"
  echo "   miniz found -> ZIP playlist enabled"
else
  echo "   miniz not present -> ZIP support disabled (drop miniz.h + miniz.c here to enable)"
fi
cd "$WORK"

echo "== compile (BTRON) =="
"$CC" -c $OPT -I. -isystem "$APPINC" $MP3FLAG $MINIZFLAG pcmplay.c -o pcmplay.o
if [ -n "$MINIZOBJ" ]; then
  "$CC" -c $OPT -I. -isystem "$APPINC" $MINIZ_DEFS miniz.c -o miniz.o
fi

echo "== link =="
"$CC" -o "$OUT" pcmplay.o $MINIZOBJ \
  -L"$BVLIB" -lapp -ltf -lmain -ldbg -llang -lg -lsys -lf -lsvc -lbms
echo "   linked: $(stat -c%s "$OUT" 2>/dev/null) bytes"

echo "== figure (databox) -> pcmplay.fsn =="
# The application figure (record 7, attr 0x1000) makes the .bz a REGISTERABLE app
# in 超漢字. pcmplay.f carries the launch fusen + app name (full-width EUC-JP
# "ＰＣＭ　Ｐｌａｙｅｒ" -- ASCII half-width garbles the 小物名; see memory).
if [ -x "$DATABOX" ] && [ -f "$WORK/pcmplay.f" ]; then
  "$DATABOX" -n "$WORK/pcmplay.f" "$FSN" 2>/tmp/pcmplay-databox.warn || true
fi
if [ -s "$FSN" ]; then
  echo "   figure: $(stat -c%s "$FSN") bytes"
else
  echo "   (no figure produced -- app may NOT be registerable; check pcmplay.f / databox)"
fi
# 仮身一覧 (0x8000/0x0001/0x8000) の実行機能付箋 figure -> vlist.fsn (原紙の record 8)
VLFSN="$WORK/vlist.fsn"
if [ -x "$DATABOX" ] && [ -f "$WORK/vlist.f" ]; then
  "$DATABOX" -n "$WORK/vlist.f" "$VLFSN" 2>/tmp/vlist-databox.warn || true
  [ -s "$VLFSN" ] && echo "   vlist figure (仮身一覧): $(stat -c%s "$VLFSN") bytes" \
                  || echo "   WARNING: vlist.fsn not produced (仮身一覧 MFUSEN missing)"
fi

# -- 原紙(=キャビネット)型パッケージング (chokanji I_DLED サンプル準拠) --------
#   本体 .bz の記録:
#     9.0x163._t                     = 実行プログラム(RT_PROG)
#     7.0x1000.pcmplay.fsn           = 機能付箋(figure) -- 実身に貼って実行する付箋
#     @0.0.0x8001.0.0x800c.form      = 原紙(=キャビネット template) を埋め込み
#   pcmplay.form = 原紙本体: mkbtf -a6 -t<キャビネット名> 8.0.fsn
#   ※ I_DLED は databox(10.0.dbx)も持つが pcmplay は opendbox(NULL) で不使用 -> 省略。
FORM="$WORK/pcmplay.form"
CABNAME=$(printf '%s' 'ＰＣＭ　Ｐｌａｙｅｒ' | iconv -f UTF-8 -t EUC-JP)   # 原紙箱に出る名前(全角)
echo "== strip + build 原紙-cabinet -> pcmplay.bz =="
"$STRIP" "$OUT"
cp "$OUT" _t
if [ -s "$FSN" ]; then
  # 原紙(=キャビネット) の記録 -- 実行機能付箋(RT_MFUSEN=8) を2つ付ける:
  #   8.0.pcmplay.fsn = PCM Player の実行機能付箋 -- 実行すると中身を全再生
  #   8.0.vlist.fsn   = 仮身一覧(0x8000/0x0001/0x8000) の実行機能付箋
  #                     -- 正規キャビネット(仮身一覧)として開き、音声仮身を出し入れできる
  # ※両方 record type 8。片方だけだともう片方の実行手段が消えるので必ず両方。
  if [ -s "$VLFSN" ]; then
    "$MKBTF" -o"$FORM" -a6 -t"$CABNAME" 8.0.pcmplay.fsn 8.0.vlist.fsn
  else
    "$MKBTF" -o"$FORM" -a6 -t"$CABNAME" 8.0.pcmplay.fsn        # fallback: 仮身一覧なし
  fi
  "$MKBTF" -o"$BZ" -a0x8003 -c -t"PCM Player" \
      9.0x163._t \
      7.0x1000.pcmplay.fsn \
      @0.0.0x8001.0.0x800c.pcmplay.form
else
  echo "   WARNING: no figure -> falling back to bare executable (not registerable)"
  "$MKBTF" -o"$BZ" -a0x8003 -c -t"PCM Player" 9.0x163._t
fi
rm -f _t
echo "   packaged: $(stat -c%s "$BZ" 2>/dev/null) bytes"

echo "== deploy =="
cp "$BZ" "$SRC/pcmplay.bz"
echo "   deployed: $SRC/pcmplay.bz"
mkdir -p "$UPLOAD"
cp "$BZ" "$UPLOAD/pcmplay.bz"
echo "   deployed: $UPLOAD/pcmplay.bz"
echo "== done =="
