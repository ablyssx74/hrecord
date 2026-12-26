#!/bin/sh
# Builds hrecord_<version>_amd64.deb and hrecord-stream_<version>_amd64.deb (run make -f Makefile.vitruvian first).
# The folders it assembles the packages in are left in /tmp.
set -e
umask 022	# (the folders in a package must not be group-writable: dpkg would change the system's own folders to match)
cd "$(dirname "$0")"
ver=$(tr -d 'v \r\n' < VERSION)-8
vos=$(dpkg-query -W -f='${Version}' vos)

# ---- hrecord: the recorder and its mixer window ----
root=$(mktemp -d)
chmod 755 "$root"
mkdir -p "$root/DEBIAN" "$root/system/apps" "$root/usr/lib/hrecord" "$root/usr/share/doc/hrecord" "$root/usr/bin" \
	"$root/system/add-ons/hrecord"
# (the mixer alone is in the apps folder, so that the dock'"'"'s drawer shows it: it lists one program for each folder there; the
# recorder is the command line program the mixer runs)
install -m 755 out-vitruvian/hrecord "$root/usr/lib/hrecord/hrecord"
install -m 755 out-vitruvian/hrecord_mixer "$root/system/apps/hRecord Mixer"
# the mixer's item for the Deskbar's tray (the mixer looks for it in /system/add-ons/hrecord)
install -m 755 out-vitruvian/hrecord_tray "$root/system/add-ons/hrecord/hrecord_tray"
ln -s /usr/lib/hrecord/hrecord "$root/usr/bin/hrecord"
cp LICENSE readme.md "$root/usr/share/doc/hrecord/"
cat > "$root/DEBIAN/postinst" <<'END'
#!/bin/sh
# a .deb carries no file attributes, and icons and signatures are looked up in them: copied from the resources
for f in "/usr/lib/hrecord/hrecord" "/system/apps/hRecord Mixer" "/system/add-ons/hrecord/hrecord_tray"; do
	resattr -O -o "$f" "$f" || true
	mimeset -f "$f" || true
done
END
chmod 755 "$root/DEBIAN/postinst"
# the entry in the Deskbar's Applications menu
mkdir -p "$root/system/data/deskbar/menu/Applications"
ln -s "/system/apps/hRecord Mixer" "$root/system/data/deskbar/menu/Applications/hRecord Mixer"
cat > "$root/DEBIAN/control" <<EOC
Package: hrecord
Version: $ver
Architecture: amd64
Maintainer: ablyssx74 <noreply@users.noreply.github.com>
Depends: vos (>= 0.7.0+git250), vos (<< 0.8~), libavformat61, libavcodec61, libavutil59, libswscale8, libswresample5, libpipewire-0.3-0t64, pipewire-bin
Recommends: hrecord-stream
Section: video
Priority: optional
Description: hrecord and hrecord_mixer, a screen and sound recorder, for Vitruvian
 Records the screen (MJPEG) and the sound of the desktop (Vorbis, from PipeWire) into a Matroska file, or the sound alone. The
 mixer window has the level meters, volume, balance, mute, an equalizer, a limiter, a live preview and the Stream live button.
 While it is open, the programs that play are heard through its mix.
EOC
dpkg-deb --root-owner-group --build "$root" "hrecord_${ver}_amd64.deb"

# ---- hrecord-stream: the H.264 encoder that streaming loads (GPL, built on x264) ----
root=$(mktemp -d)
chmod 755 "$root"
mkdir -p "$root/DEBIAN" "$root/usr/lib/hrecord" "$root/usr/share/doc/hrecord-stream"
install -m 755 out-vitruvian/hrecord_x264.so "$root/usr/lib/hrecord/hrecord_x264.so"
cp stream/README.md "$root/usr/share/doc/hrecord-stream/"
cat > "$root/DEBIAN/control" <<EOC
Package: hrecord-stream
Version: $ver
Architecture: amd64
Maintainer: ablyssx74 <noreply@users.noreply.github.com>
Depends: hrecord (>= $ver), libx264-164
Section: video
Priority: optional
Description: Live streaming (H.264 encoder) for hrecord on Vitruvian
 The H.264 add-on that hrecord loads for Stream live, to RTMP and RTSP servers, on a computer without an NVIDIA card (with one,
 hrecord uses the card's own encoder and needs no add-on). It is GPL because it is built on x264.
EOC
dpkg-deb --root-owner-group --build "$root" "hrecord-stream_${ver}_amd64.deb"
