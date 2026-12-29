#!/bin/sh
# Builds what is given to players: build/Koi-Linux.flatpak, for every distribution. Needs flatpak and flatpak-builder.
set -e
cd "$(dirname "$0")"
id=io.github.thomashbrnrd.Koi store=https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak remote-add --user --if-not-exists flathub "$store"
[ -z "$KOI_VERSION" ] || { printf %s "$KOI_VERSION" > version; trap 'rm version' EXIT; }
flatpak-builder --user --force-clean --disable-rofiles-fuse --install-deps-from=flathub --repo=../build/repo --state-dir=../build/flatpak ../build/linux linux/$id.json
flatpak build-bundle ../build/repo ../build/Koi-Linux.flatpak $id --runtime-repo="$store"
