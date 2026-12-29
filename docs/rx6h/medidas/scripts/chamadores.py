# Uso: python3 -I chamadores.py <rx6h_prof> <bin> <arquivo ee_*.bin> <trecho do nome>
import sys, runpy, struct, collections, os
pasta, binario, arq, alvo = sys.argv[1:5]
sys.argv = ['x', pasta, binario, '0']
g = runpy.run_path('' + os.path.join(os.path.dirname(os.path.abspath(__file__)), 'analisa.py') + '')
nome, lib = g['nome'], g['lib']
d = open(os.path.join(pasta, arq), 'rb').read()
n = struct.unpack_from('<IIQQQ', d, 0)[3]
c = collections.Counter(); tot = 0
for k in range(n):
    pc, lr = struct.unpack_from('<QQ', d, 32 + 16 * k)
    r = nome(pc) or ('LIB ' + lib(pc))
    if alvo in r:
        tot += 1
        q = nome(lr) or ('LIB ' + lib(lr))
        c[q[:100]] += 1
print(alvo, tot, 'amostras de', n)
for q, v in c.most_common(12):
    print(f'  {v*100/max(tot,1):5.1f}%  {q}')
