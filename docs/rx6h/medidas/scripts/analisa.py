# RX6H: le rx6h_prof/ (amostras do medidor) e diz onde cada thread gasta o tempo.
# Uso: python3 -I analisa.py <pasta rx6h_prof> <armsx2-sdl sem strip> [top]
import sys, os, struct, bisect, collections
if os.environ.get('RX6H_PYLIB'):
    sys.path.insert(0, os.environ['RX6H_PYLIB'])
from elftools.elf.elffile import ELFFile

pasta, binario = sys.argv[1], sys.argv[2]
top = int(sys.argv[3]) if len(sys.argv) > 3 else 25

# simbolos do binario (C++ do emulador)
syms = []
with open(binario, 'rb') as f:
    e = ELFFile(f)
    st = e.get_section_by_name('.symtab')
    for s in st.iter_symbols():
        if s['st_info']['type'] == 'STT_FUNC' and s['st_value'] and s['st_size']:
            syms.append((s['st_value'], s['st_size'], s.name))
syms.sort()
sym_start = [s[0] for s in syms]

# base de carga do binario (PIE) pelo maps
base = None
for ln in open(os.path.join(pasta, 'maps.txt')):
    p = ln.split()
    if len(p) >= 6 and p[5].endswith('armsx2-sdl') and p[2] == '00000000':
        base = int(p[0].split('-')[0], 16); break
lo_bin = base; hi_bin = None
with open(binario, 'rb') as f:
    if ELFFile(f)['e_type'] == 'ET_EXEC':
        base = 0  # nao PIE: os enderecos dos simbolos ja sao os de execucao
for ln in open(os.path.join(pasta, 'maps.txt')):
    p = ln.split()
    if len(p) >= 6 and p[5].endswith('armsx2-sdl'):
        hi_bin = int(p[0].split('-')[1], 16)

# blocos do JIT: ultimo registro vence (o cache pode ser recompilado)
jit = {}
jp = os.path.join(pasta, 'jit.map')
if os.path.exists(jp):
    for ln in open(jp, errors='ignore'):
        p = ln.split(' ', 2)
        if len(p) == 3:
            jit[int(p[0], 16)] = (int(p[1], 16), p[2].strip())
jit_start = sorted(jit)

def nome(a):
    if base is not None and lo_bin <= a < hi_bin:
        r = a - base
        i = bisect.bisect_right(sym_start, r) - 1
        if i >= 0 and r < syms[i][0] + syms[i][1]:
            return 'EMU ' + syms[i][2][:90]
        return 'EMU ?'
    i = bisect.bisect_right(jit_start, a) - 1
    if i >= 0 and a < jit_start[i] + jit[jit_start[i]][0]:
        return 'JIT ' + jit[jit_start[i]][1]
    return None

mapas = []
for ln in open(os.path.join(pasta, 'maps.txt')):
    p = ln.split()
    a0, a1 = (int(x, 16) for x in p[0].split('-'))
    mapas.append((a0, a1, p[5].split('/')[-1] if len(p) >= 6 else '[anonima]'))
def lib(a):
    for a0, a1, n in mapas:
        if a0 <= a < a1:
            return n
    return '?'

for fn in sorted(os.listdir(pasta)):
    if not fn.endswith('.bin') or fn.startswith('jit_'):  # jit_ee.bin e a copia do codigo, nao amostras
        continue
    d = open(os.path.join(pasta, fn), 'rb').read()
    magic, ver, iv, n, lost = struct.unpack_from('<IIQQQ', d, 0)
    off = 32
    c = collections.Counter(); grupos = collections.Counter()
    for k in range(n):
        pc, lr = struct.unpack_from('<QQ', d, off + 16 * k)
        r = nome(pc)
        if r is None:
            r = 'LIB ' + lib(pc)
        elif r.startswith('EMU'):
            q = nome(lr)  # chamado de dentro do JIT: atribui ao bloco do PS2 que chamou
            if q and q.startswith('JIT'):
                r = r + '  <-  ' + q
        c[r] += 1
        grupos[r.split(' ', 1)[0].split('/')[0]] += 1
    print(f'== {fn}: {n} amostras, perdidas {lost} (o intervalo real depende do relogio do kernel)')
    print('   por tipo: ' + ', '.join(f'{g} {v*100/max(n,1):.1f}%' for g, v in grupos.most_common()))
    for r, v in c.most_common(top):
        print(f'   {v*100/max(n,1):5.1f}%  {r}')
