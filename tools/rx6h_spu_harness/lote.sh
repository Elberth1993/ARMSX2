#!/bin/bash
# Compara: referencia (blocos 0, lazy 0) contra lazy 1, blocos 1 lazy 0, blocos 1 lazy 1. Perfis 0-3, N sementes.
cd "$(dirname "$0")/out"
N=${1:-60}; EV=${2:-20000}
ok=0; bad=0
run() { ./t $1 $2 $3 $EV $4 2>/dev/null; }
for p in ${PERFIS:-0 1 2 3 4 5 6 7}; do
 for s in $(seq 1 $N); do
  sd=$((s*7919+p))
  ref=$(run $sd 0 0 $p | head -1 | cut -d'|' -f2)
  for m in "0 1" "1 0" "1 1"; do
   out=$(run $sd $m $p)
   got=$(echo "$out" | head -1 | cut -d'|' -f2)
   if [ "$ref" == "$got" ]; then ok=$((ok+1)); else bad=$((bad+1)); echo "DIFERENTE semente $sd perfil $p modo $m"; fi
   [ "$m" == "1 1" ] && echo "p$p s$sd $(echo "$out" | sed -n 2p)" >> lote_contadores.txt
  done
 done
 echo "perfil $p feito: iguais $ok diferentes $bad"
done
echo "FIM iguais $ok diferentes $bad"
