#!/bin/sh
# The RAK4630 runs the T-Echo's nRF52 application, journal and UF2 packing
# with its own board file. HEADLESS turns USB into the main interface.
# There is no display, so no graphics library is needed.
#
# ARDUINO_CLI selects the compiler front end. From WSL, a Windows
# arduino-cli.exe also works: the script hands it Windows paths.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out="$root/build-rak4630"
sketch="$out/rak4630"
cli=${ARDUINO_CLI:-arduino-cli}
native() { case $cli in *.exe) wslpath -m "$1" ;; *) printf '%s\n' "$1" ;; esac; }

rm -rf "$sketch"
mkdir -p "$sketch" "$out/arduino-user"
cp "$root/techo/app.c" "$root/techo/backlog.c" "$root/techo/backlog.h" "$root/techo/journal.cpp" \
   "$root/techo/board.h" "$sketch/"
cp "$root"/rak4630/*.cpp "$root"/rak4630/*.ino "$sketch/"
for name in radio.c radio.h radio_bus.h sampler.c decoder.c receiver.h selftest.h observation.c history.c history.h tuning.c tuning.h cpr.c cpr.h sleep.c sleep.h; do
    cp "$root/main/$name" "$sketch/"
done
cp -R "$root/main/demod" "$root/main/vendor" "$sketch/"
(cd "$sketch" && cmake -P "$root/models/assets.cmake")
case $cli in *.exe)
    sed -i "s|\"$root/|\"$(native "$root")/|g" "$sketch/models.S"
    export WSLENV="${WSLENV:+$WSLENV:}ARDUINO_DIRECTORIES_USER/p" ;;
esac
export ARDUINO_DIRECTORIES_USER="$out/arduino-user"
"$cli" compile --fqbn adafruit:nrf52:pca10056 --build-path "$(native "$out/obj")" \
    --build-property "compiler.c.extra_flags=-DMAX_PENDING=12 -DLEAN_FIRST_PASS -DHEADLESS=1 -I\"$(native "$sketch")\"" \
    "$(native "$sketch")"
python3 "$root/techo/uf2.py" "$out/obj/rak4630.ino.hex" "$out/rak4630-adsb.uf2"
