# Uso: python3 -I linhas.py <rx6h_prof> <bin> <ee_*.bin> <trecho do nome>  -> pcs mais quentes dentro da funcao, com a cadeia inline
import sys, runpy, struct, collections, os, subprocess
pasta, binario, arq, alvo = sys.argv[1:5]
sys.argv = ['x', pasta, binario, '0']
g = runpy.run_path('' + os.path.join(os.path.dirname(os.path.abspath(__file__)), 'analisa.py') + '')
nome = g['nome']; base = g['base'] or 0
d = open(os.path.join(pasta, arq), 'rb').read()
n = struct.unpack_from('<IIQQQ', d, 0)[3]
c = collections.Counter(); tot = 0
for k in range(n):
    pc, lr = struct.unpack_from('<QQ', d, 32 + 16 * k)
    r = nome(pc)
    if r and alvo in r:
        tot += 1; c[pc - base] += 1
top = c.most_common(400)
addrs = [hex(a) for a, _ in top]
out = subprocess.run(['addr2line', '-e', binario, '-i', '-f', '-C', '-s', '-a'] + addrs, capture_output=True, text=True).stdout
# agrupa por linha mais interna
blocos = out.split('0x')[1:]
porlinha = collections.Counter(); cad = {}
for (a, v), b in zip(top, blocos):
    ls = b.strip().split('\n')[1:]
    pares = [(ls[i], ls[i+1]) for i in range(0, len(ls) - 1, 2)]
    if not pares: continue
    chave = pares[0][1].split(' ')[0]
    porlinha[chave] += v
    cad.setdefault(chave, ' < '.join(f'{f[:40]}@{l.split(" ")[0]}' for f, l in pares[:4]))
print(alvo, tot, 'amostras; top400 pcs cobrem', sum(v for _, v in top))
for k, v in porlinha.most_common(25):
    print(f'{v*100/tot:5.1f}%  {cad[k][:230]}')
