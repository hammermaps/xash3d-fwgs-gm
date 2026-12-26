#!/bin/bash

. scripts/lib.sh

# not checked out by default, needed for --enable-tui
git submodule update --init --checkout 3rdparty/maintui || die

curl -L "https://github.com/libsdl-org/SDL/releases/download/release-$SDL3_VERSION/SDL3-devel-$SDL3_VERSION-VC.zip" -o SDL3.zip
7z x SDL3.zip
mv "SDL3-$SDL3_VERSION" SDL3_VC

if [ "$GH_CPU_ARCH" = "i386" ]; then
	rustup target add i686-pc-windows-msvc

	# YY-Thunks obj for Windows XP support
	curl -L "https://github.com/Chuyu-Team/YY-Thunks/releases/download/$YY_THUNKS_VERSION/YY-Thunks-Objs.zip" -o yy-thunks.zip
	7z e yy-thunks.zip "objs/x86/YY_Thunks_for_WinXP.obj" -o"3rdparty/yy-thunks" -y
	rm yy-thunks.zip
fi

curl -L https://github.com/FWGS/potential-meme/releases/download/prebuilts/mingw-w64-x86_64-pkgconf-1.2.3.0-1-any.pkg.tar.zst -o pkgconf.tar.zst
7z x pkgconf.tar.zst
7z x pkgconf.tar
rm pkgconf.tar*
mv mingw64 pkgconf

FFMPEG_ARCHIVE=$(get_ffmpeg_archive)
curl -L "https://github.com/FWGS/FFmpeg-Builds/releases/download/latest/$FFMPEG_ARCHIVE.zip" -o ffmpeg.zip
if [ -f ffmpeg.zip ]; then
	7z x ffmpeg.zip
	mv "$FFMPEG_ARCHIVE" ffmpeg
fi
