# Uso: python3 -I jitblocos.py <rx6h_prof> <bin> <ee_*.bin> -> concentracao das amostras do JIT por bloco
import sys, runpy, struct, collections, os
pasta, binario, arq = sys.argv[1:4]
sys.argv = ['x', pasta, binario, '0']
import io, contextlib
with contextlib.redirect_stdout(io.StringIO()):
    g = runpy.run_path('' + os.path.join(os.path.dirname(os.path.abspath(__file__)), 'analisa.py') + '')
nome = g['nome']
d = open(os.path.join(pasta, arq), 'rb').read()
n = struct.unpack_from('<IIQQQ', d, 0)[3]
c = collections.Counter(); tot = 0; tam = {}
for k in range(n):
    pc, lr = struct.unpack_from('<QQ', d, 32 + 16 * k)
    r = nome(pc)
    if r and r.startswith('JIT'):
        tot += 1; c[r] += 1
print('JIT', tot, 'de', n, f'({tot*100/n:.1f}%)', 'blocos distintos', len(c))
acum = 0
for i, (r, v) in enumerate(c.most_common()):
    acum += v
    if i < 25: print(f'  {v*100/n:5.2f}% EE  acum {acum*100/tot:5.1f}% do JIT  {r}')
for lim in (10, 50, 100, 200, 500):
    print(f'top {lim}: {sum(v for _, v in c.most_common(lim))*100/tot:.1f}% do JIT')
