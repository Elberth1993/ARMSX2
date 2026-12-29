# Uso: python3 -I jitdis.py <rx6h_prof> <bin> <ee_*.bin> [N blocos]
# Desmonta os N blocos do JIT mais quentes (jit_ee.bin) e marca, por instrucao, as amostras do perfil.
import sys, runpy, struct, collections, os, io, contextlib
if os.environ.get('RX6H_PYLIB'):
    sys.path.insert(0, os.environ['RX6H_PYLIB'])
import capstone
pasta, binario, arq = sys.argv[1:4]
N = int(sys.argv[4]) if len(sys.argv) > 4 else 5
sys.argv = ['x', pasta, binario, '0']
with contextlib.redirect_stdout(io.StringIO()):
    g = runpy.run_path('' + os.path.join(os.path.dirname(os.path.abspath(__file__)), 'analisa.py') + '')
jit, jit_start = g['jit'], g['jit_start']
import bisect
spans = []
d = open(os.path.join(pasta, 'jit_ee.bin'), 'rb').read(); o = 0
while o + 16 <= len(d):
    a, n = struct.unpack_from('<QQ', d, o); spans.append((a, d[o+16:o+16+n])); o += 16 + n
def mem(a, n):
    for b, by in spans:
        if b <= a and a + n <= b + len(by): return by[a-b:a-b+n]
s = open(os.path.join(pasta, arq), 'rb').read()
n = struct.unpack_from('<IIQQQ', s, 0)[3]
porpc = collections.Counter(); porbloco = collections.Counter()
for k in range(n):
    pc, lr = struct.unpack_from('<QQ', s, 32 + 16 * k)
    i = bisect.bisect_right(jit_start, pc) - 1
    if i >= 0 and pc < jit_start[i] + jit[jit_start[i]][0]:
        porpc[pc] += 1; porbloco[jit_start[i]] += 1
md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
for b, v in porbloco.most_common(N):
    tam, nome = jit[b]
    code = mem(b, tam)
    print(f'=== {nome} {tam} bytes, {v*100/n:.2f}% EE')
    if code is None: print('  (fora da copia)'); continue
    for ins in md.disasm(code, b):
        c = porpc.get(ins.address, 0)
        print(f'{c:5d} {ins.address-b:5x}  {ins.mnemonic:8s} {ins.op_str}')
