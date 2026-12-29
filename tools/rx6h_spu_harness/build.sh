#!/bin/bash
# RX6H: teste do som em blocos no PC. Monta o SPU2 de verdade para x86 (caminho escalar) com main.cpp (programas
# aleatorios contra o SPU2) e raw.cpp (o resto do emulador como stubs). lote.sh compara os modos: tem de dar tudo igual.
# Uso: ZIG=/caminho/zig ./build.sh && ./lote.sh 250 40000
set -e
H=$(cd "$(dirname "$0")" && pwd)
cd "$H/../.."
Z=${ZIG:-zig}
O=$H/out; mkdir -p $O
I="-I. -Ipcsx2 -I3rdparty/fmt/include -I3rdparty/include -I3rdparty/fast_float/include -I3rdparty/simpleini/include -I3rdparty/rapidyaml/include -I3rdparty/ccc/src"
F="-target x86_64-linux-gnu.2.35 -mcpu=x86_64_v3 -std=c++20 -O2 -g -DNDEBUG -D_ARCH_64 -D_M_X86 -DRX6H_SPU_HARNESS -include cstdio -include cstdlib"
mkdir -p $O/obj
for f in Mixer ADSR Reverb ReverbResample ReadInput spu2sys Dma RegTable spu2 spu2freeze; do
  $Z c++ $F $I -c pcsx2/SPU2/$f.cpp -o $O/obj/$f.o &
done
$Z c++ $F $I -c $(dirname $O)/main.cpp -o $O/obj/main.o &
$Z c++ -target x86_64-linux-gnu.2.35 -O1 -c $(dirname $O)/raw.cpp -o $O/obj/raw.o &
wait
$Z c++ -target x86_64-linux-gnu.2.35 $O/obj/*.o -o $O/${OUT:-t}
echo montado
