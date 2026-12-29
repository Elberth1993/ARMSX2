# RX6H — medidas do PS2 (Mega Man X8, SLUS-20960)

Console: RX6H, RK3326 (4x Cortex-A35 a 1392 MHz), Mali-G31 a 580 MHz, dArkOSRE. Jogo de teste: Mega Man X8 (CRC 196DF4E5), sempre no mesmo trecho pesado.
Meta: 60 fps na velocidade normal do jogo. Cada pasta é uma rodada no console.

| Rodada | Commit | O que mudou | fps no trecho |
|---|---|---|---|
| beta_gs1 | 45089f1 | GS em blocos (run program com uma textura) | ~29 |
| sem_autoflush1 | 45089f1 | + UserHacks_AutoFlushLevel = 0 no jogo | ~34 |
| sem_linhas1 | 45089f1 | + [EmuCore/GS] Rx6hLineRuns = false | ~36 |
| fatia1 | 329fd96 | teto da fatia da IOP (Rx6hIopSliceCap 196608) e Rx6hIopTightLag 1572864 | ~33 (sem ganho) |
| corte1 | 81e37d4 | Rx6hEeWaitCycles 12288, iopThreadDeferSif = true, Rx6hIopSliceCap 49152 | ~37 |
| pausa1 | d36780d | Rx6hIopWaitSpin = true; medida do alcance da IOP nas pausas | ~43 (trecho pode não ser o mesmo) |

Arquivos de cada rodada:
- `contadores.csv`: contadores do emulador, uma linha a cada 5 s (colunas pelo cabeçalho; as linhas são acumuladas, a medida é a diferença).
- `perfil.txt`: amostras de 1 ms por thread (EE, GS, VU1, IOP), por função do emulador e por bloco do JIT.
- `emulog_filtrado.txt`: só as linhas PerfLog, IOP thread e Placement do log.
- `nucleos_resumo.txt` (pausa1): resumo do diagnóstico de núcleos (uso, frequências, temperatura).

Scripts (`scripts/`, Python 3; `RX6H_PYLIB` aponta para uma pasta com pyelftools e capstone):
- `analisa.py <rx6h_prof> <armsx2-sdl sem strip> [N]`: o `perfil.txt`.
- `csv_gs.py <contadores.csv> [t0 t1]`: resumo dos contadores numa janela.
- `chamadores.py`, `linhas.py`, `jitblocos.py`, `jitdis.py`: quem chama uma função, linhas quentes dentro dela, concentração do JIT por bloco e desmontagem dos blocos quentes.

Com os dados publicados aqui só roda o `csv_gs.py`. Os outros scripts precisam do que fica no console e não se publica: as amostras brutas (`*_<tid>.bin`, `maps.txt`, `jit.map`), o `jit_ee.bin` (para o `jitdis.py`) e o binário sem strip do artefato do CI do commit da rodada. Sem `RX6H_PYLIB`, rode sem `-I` com pyelftools/capstone instalados.

Não estão aqui (não se publicam): BIOS, jogo, cartões de memória, savestates, os ini do console, o código do jogo traduzido (jit_ee.bin) e as amostras brutas.
