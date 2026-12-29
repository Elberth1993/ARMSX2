# RX6H: resumo do contadores.csv da rodada (GS em blocos, pedidos a Mali, espera da EE pela IOP).
# Uso: python3 -I csv_gs.py <contadores.csv> [t_inicio_s t_fim_s]  (tempos relativos a primeira linha do cabecalho atual)
import sys, csv

path = sys.argv[1]
rows, head = [], None
for r in csv.reader(open(path)):
    if r and r[0] == 't_ms':
        head, rows = r, []  # so o ultimo cabecalho (o arquivo pode ter rodadas anteriores)
        continue
    if head and len(r) == len(head):
        rows.append([int(x) for x in r])
if len(rows) < 2:
    sys.exit('poucas linhas')
t0 = rows[0][0]
a, b = rows[0], rows[-1]
if len(sys.argv) > 3:
    lo, hi = float(sys.argv[2]) * 1000, float(sys.argv[3]) * 1000
    sel = [r for r in rows if lo <= r[0] - t0 <= hi]
    if len(sel) < 2:
        sys.exit(f'janela {sys.argv[2]}-{sys.argv[3]} s com menos de 2 linhas no CSV')
    a, b = sel[0], sel[-1]
ix = {n: i for i, n in enumerate(head)}
def d(n):
    return b[ix[n]] - a[ix[n]] if n in ix else 0
secs = (b[0] - a[0]) / 1000
frames = d('frame')
print(f'janela {secs:.0f} s, quadros (vsync) {frames}, {frames / max(secs, 1e-9):.1f}/s')
draws = d('gs_draws')
pf = lambda x: x / max(frames, 1)
print(f'lotes do GS {draws} = {pf(draws):.0f}/quadro, indices por lote {d("gs_draw_indices") / max(draws, 1):.1f}')
print('  tamanho: ' + ', '.join(f'{n[7:]} {d(n) * 100 / max(draws, 1):.0f}%' for n in ['gs_lot_1_6', 'gs_lot_7_60', 'gs_lot_61_600', 'gs_lot_601_up']))
print('  tipo: ' + ', '.join(f'{n[8:]} {d(n) * 100 / max(draws, 1):.0f}%' for n in ['gs_prim_point', 'gs_prim_line', 'gs_prim_tri', 'gs_prim_sprite']))
fl = sorted(((d(n), n[9:]) for n in head if n.startswith('gs_flush_')), reverse=True)
print('  fechou por: ' + ', '.join(f'{n} {v * 100 / max(draws, 1):.0f}%' for v, n in fl if v))
ctx = d('gs_flush_contextchange')
dr = sorted(((d(n), n[9:]) for n in head if n.startswith('gs_dirty_')), reverse=True)
print('  troca de contexto, registro mudado: ' + ', '.join(f'{n} {v * 100 / max(ctx, 1):.0f}%' for v, n in dr[:10] if v))
pm = [n for n in head if n.startswith('pm_')]
print('pedidos a Mali por quadro: ' + ', '.join(f'{n[3:].rsplit("_", 1)[0]} {pf(d(n)):.1f}' for n in pm if d(n)))
lag = d('iop_lag_stall_ns') / 1e9
print(f'EE esperando a IOP: {lag:.2f} s de {secs:.0f} s ({lag * 100 / max(secs, 1e-9):.1f}%), esperas {d("iop_lag_spins")}, '
      f'achou IOP dormindo {d("iop_lag_parked_stall_ns") / 1e9:.2f} s, ociosa {d("iop_lag_idle_stall_ns") / 1e9:.2f} s')
print(f'  regras: mascara {b[ix["rules_mask"]]} limite apertado {b[ix["rules_tight"]]}; testes {d("rules_tests")}')
for n in ['window', 'idle_out', 'idle_any', 'stream', 'boot', 'mailbox', 'poll']:
    t = d(f'rule_{n}_tests')
    if t:
        print(f'  {n}: {t * 100 / max(d("rules_tests"), 1):.0f}% dos testes, {d(f"rule_{n}_cycles") * 100 / max(d("rules_cycles"), 1):.0f}% dos ciclos, ativou {d(f"rule_{n}_on")}')
