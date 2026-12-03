# OpenWrt para o D-Link DIR-846 (HW A1)

<p align="center"><img src="docs/photos/dir846-painel-frontal.png" alt="Painel frontal do D-Link DIR-846 A1 com os LEDs de energia, internet, WPS, 2,4 GHz e 5 GHz" width="640"></p>

Porte do OpenWrt para o **D-Link DIR-846 A1** (SoC Realtek RTL8197F, switch RTL8367S, rádio 5 GHz RTL8812BR), feito **sem console
serial**: toda a depuração foi pela rede, com recuperação só pelo TFTP do bootloader.

Este repositório é um **fork** da receita de build do DIR-842 R1 feita por
[ADCDS](https://github.com/ADCDS/openwrt-dlink-dir842-r1) (veja [Relação com o DIR-842](#relação-com-o-dir-842-e-o-projeto-original)).
O branch padrão, `dir846`, é o do DIR-846.

## ⚠️ Leia antes de gravar

| Função | Estado |
|---|---|
| LAN gigabit (4 portas) | 🟢 estável: 941 Mbit/s entre portas; testada com reboot, boot frio e rajadas UDP de 200 Mbit/s |
| SSH / LuCI / `sysupgrade` | 🟢 |
| Voltar ao firmware de fábrica | 🟢 testado (TFTP do `.bin` oficial) |
| WAN IPv4 | 🟡 usável (use a **T8b**): DHCP, DNS e NAT (~157 Mbit/s). O vazamento do TX da CPU para o jack WAN foi corrigido na T7b (0 em 14,9 milhões de quadros no fio) e, na T8b, também o pacote da LAN que ainda saía pela WAN durante o desligamento/reboot. Testada contra um provedor emulado; provedor real ainda não |
| WAN IPv6 | 🟡 a WAN do próprio roteador (`wan6`) funciona e não vaza endereços da LAN; IPv6 para os computadores da LAN ainda não foi testado |
| Detecção de cabo WAN desconectado | 🟡 existe e foi testada, mas vem **desligada** por padrão (`echo 1 > /sys/module/rtl819x/parameters/wan_carrier_poll`) |
| **Wi-Fi 2,4 GHz e 5 GHz** | 🔴 **ainda não funciona** |

**Hoje serve como switch gigabit gerenciável e como roteador com fio em IPv4.** Sem Wi-Fi, ainda não substitui um roteador doméstico;
se você precisa de Wi-Fi, fique com o firmware de fábrica.

- Só para o **DIR-846 H/W A1** (veja a etiqueta embaixo do aparelho). Outras revisões não foram testadas.
- Nenhuma imagem daqui escreve no bootloader (`mtd0`, `0x0–0x60000`). Se o OpenWrt não subir, o modo recuperação do
  bootloader continua disponível (abaixo).
- **Nunca** use `sysupgrade -F`. **Nunca** mande a imagem `*sysupgrade.bin` por TFTP.

## Versões
Na aba **[Releases](https://github.com/Botelho89/openwrt-dlink-dir846/releases)**, cada versão traz as imagens, o manifest e o
`SHA256SUMS`. **Confira o hash antes de gravar.**

| Versão | Use? | O que é |
|---|---|---|
| **`t8b`** (2026-12-02) | ✅ **recomendada** | WAN desce antes da LAN no desligamento; driver mais robusto (DMA, interrupções, watchdog de TX); conferência VLAN×porta no RX; detecção de cabo WAN (desligada por padrão) |
| `t7b` (2026-11-29) | volta conhecida | primeira com a WAN usável: corrige o vazamento do TX da CPU para o jack WAN |
| `t6c` (2026-11-29) | ⚠️ só como switch | corrige o travamento da LAN sob carga, mas **vaza pelo jack WAN** o tráfego que o roteador manda para a LAN. Não ligue a WAN com ela |

| Arquivo | Para quê | Como enviar |
|---|---|---|
| `openwrt-realtek-rtl8197f-DIR846A1-squashfs-factory.bin` | 1ª instalação e recuperação | só por TFTP, no modo recuperação |
| `openwrt-realtek-rtl8197f-DIR846A1-squashfs-sysupgrade.bin` | atualizar um OpenWrt já instalado | só por `sysupgrade` (mantém as configurações) |
| `openwrt-realtek-rtl8197f-DIR846A1-initramfs-factory.bin` | testar sem gravar nada permanente | TFTP; roda da RAM |

## Instalar (por TFTP, a partir do firmware de fábrica)
1. No computador: IP fixo `192.168.1.10`, máscara `255.255.255.0`, cabo numa porta **LAN** do roteador.
2. **Modo recuperação:** com o roteador fora da tomada, **segure o botão WPS/Reset**, ligue, espere ~5 s e solte.
   O bootloader fica em `192.168.1.6`. Ele **não responde ping**, mas responde ARP e TFTP.
3. Envie a imagem:
   ```sh
   curl --tftp-no-options -T openwrt-realtek-rtl8197f-DIR846A1-squashfs-factory.bin tftp://192.168.1.6/fw.bin
   # Windows: tftp -i 192.168.1.6 put openwrt-realtek-rtl8197f-DIR846A1-squashfs-factory.bin
   ```
4. Espere **2–3 minutos sem desligar**: o bootloader grava e reinicia sozinho.
5. Volte o computador para DHCP. Acesse `ssh root@192.168.1.1` (sem senha no 1º acesso) e defina uma com `passwd`.

**Atualizar:** copie o `*sysupgrade.bin` para `/tmp` (`scp -O`), confira com `sha256sum` e rode `sysupgrade -v /tmp/<arquivo>`.

**Voltar à fábrica:** baixe o firmware oficial do DIR-846 no site da D-Link e grave pelos mesmos passos 1–4.

**Não voltou?** Espere 5 min e desligue/ligue. Ainda nada? Modo recuperação (passo 2) e grave de novo uma imagem que
funcionava, ou a de fábrica. Se nem o ARP em `192.168.1.6` responder, pare e abra uma *issue*.

## Compilar
Precisa de um host Debian 11 (bullseye) ou container equivalente (veja o `Dockerfile`), em disco **ext4**, com ~15 GB livres.
```sh
git clone -b dir846 https://github.com/Botelho89/openwrt-dlink-dir846 && cd openwrt-dlink-dir846
./build.sh            # 1º build: clona o fork ggbruno, aplica files/ e compila o perfil do 842 (horas na 1ª vez)
cp seed-dir846.config openwrt/.config
cd openwrt && make defconfig && make -j"$(nproc)"
ls bin/targets/realtek/rtl8197f/*DIR846A1*
```
Ao mudar algo em `files/`, copie de novo (`cp -a files/. openwrt/`) antes do `make`. O `build.sh` só faz isso na primeira vez.
Cada versão é uma tag (`git checkout t8b` reproduz a imagem da Release `t8b`).

## O que este branch muda em relação ao DIR-842
- **Perfil `DIR846A1`:** DTS (`files/target/linux/realtek/dts/DIR846A1.dts`), imagem `cs6c` com `burnAddr 0x60000`
  (sem a assinatura do 842), MACs lidos do bloco `hw` do bootloader, `sysupgrade`.
- **Switch RTL8367S-VB (`0x00a0`):** CPU na **porta 7 (EXT2)**, não na 6 do 842; CPU-tag (trap 7) e VLANs LAN/WAN.
- **Driver `rtl819x`:**
  - reset completo do switch-core (nível 3) em todo `open()` de `eth0`, que cura um estado travado herdado do bootloader;
  - **RX pareia cabeçalho e buffer pelo elo que o hardware grava** (`rx_follow_mbuf=1`), como o SDK original da Realtek.
    O porte casava os dois anéis DMA pelo índice, e sob carga eles se desencontram: cada pacote saía com o tamanho de outro
    e a LAN travava. Corrigido no marco T6c: 48/48 rajadas sem travar;
  - **máscara de portas no TX da CPU** (`tx_vlan_portmask`, T7b): quadros para a LAN não saem mais pelo jack WAN;
  - T8b: espera o DMA parar antes de liberar os anéis, `GIMR` protegido contra concorrência, watchdog de TX com fila controlada
    (`tx_timeout_reset`, padrão só conta), conferência VID×porta de origem no RX (`rx_pid_check`) e leitura do link da porta WAN
    do switch para o carrier da `eth0.1` (`wan_carrier_poll`).
- **Desligamento:** `/etc/init.d/dir846-wan-shutdown` derruba `wan`/`wan6` antes da LAN, para nenhum pacote da LAN sair pela WAN.

## Relação com o DIR-842 e o projeto original
- A base é a receita de [ADCDS/openwrt-dlink-dir842-r1](https://github.com/ADCDS/openwrt-dlink-dir842-r1) para o **DIR-842 R1**, que
  usa o mesmo SoC e o mesmo switch. O README original está em [`README-DIR842.md`](README-DIR842.md); os documentos em `docs/` são, em
  sua maioria, do projeto original e descrevem o hardware em comum.
- O perfil do DIR-842 continua no código; este branch não o altera de propósito. Várias correções do driver `rtl819x` feitas aqui
  provavelmente valem também para o 842 (mesmo driver); a ideia é oferecê-las ao projeto original.
- O que é diferente no 846: rádio 5 GHz (RTL8812BR, sem driver ainda), layout da flash, bootloader (boot code Realtek com TFTP em
  `192.168.1.6`) e a porta de CPU do switch.

## Licença e créditos
GPL-2.0, como o projeto original. Base: [ADCDS/openwrt-dlink-dir842-r1](https://github.com/ADCDS/openwrt-dlink-dir842-r1),
sobre o fork `ggbruno/openwrt`. Este projeto não tem relação com a D-Link nem com a Realtek.
