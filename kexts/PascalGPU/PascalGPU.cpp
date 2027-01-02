// SPDX-License-Identifier: GPL-3.0-only
// Based on PascalPost by Stefano Mastrodonato.
// Modifications Copyright (c) 2026 meqinxi-hub (https://github.com/meqinxi-hub/mx350-macos-driver)
//   (GP107/MX350 580 PMU LS RTOS, NAFLL/Vcore scaling, GDDR5 MCLK training,
//    16-channel PFIFO Runlist, host-page import Selector 19, and S3 sleep/wake).
//
// PascalGPU 0.46.0-v7.0 (originally PascalPost 0.42.0).
//
// PRIMO KEXT CHE SCRIVE SULLA GPU. Si attiva solo con il boot-arg -ppost: senza, probe() rifiuta il
// dispositivo e lo prende PascalProbe (punteggio più basso). Tutto quello che scrive è volatile
// (registri e memoria interna del PMU): la flash della scheda non viene toccata.
//
// Sequenza copiata da nouveau (Linux, MIT): subdev/devinit/gm200.c (gm200_devinit_post, pmu_load,
// pmu_code, pmu_data, pmu_args, pmu_exec), falcon/gm200.c e falcon/gp102.c (reset del falcon PMU),
// subdev/bios/pmu.c (descrittori delle app PMU). Analisi in ANALISI_04_POST_GP107.md.
//
//   1. legge la VBIOS dal metodo ACPI PEGP._ROM (come PascalProbe 0.3.0);
//   2. se il POST è già fatto (0x02240c bit 1) non fa niente;
//   3. reset del falcon PMU, carica l'app DEVINIT (tipo 0x04) e le tabelle di init (BIT 'I'), la esegue
//      e aspetta la fine (0x10a040 bit 0x2000, massimo 2 s);
//   4. carica ed esegue l'app PRE_OS (tipo 0x01), come nouveau;
//   5. rilegge lo stato e la VRAM;
//   6. dopo il POST legge e pubblica i registri di bind delle BAR (0x1700, 0x1704, 0x1710, 0x1714) e
//      lo stato VPR (0x100cd0), tutti in sola lettura;
//   7. per sei offset legge 64 byte da BAR1 e 64 byte dallo stesso indirizzo fisico tramite la finestra
//      PRAMIN (BAR0 + 0x700000, base in 0x1700) e pubblica se coincidono. L'unica scrittura è il
//      registro della finestra 0x1700, rimesso al valore originale alla fine. La VRAM non viene scritta.
//      Analisi in ANALISI_05_BAR1_VRAM.md.
//   8. (novità 0.5.0) SOLO con il boot-arg -ppostwr: primo test di scrittura nella VRAM, progettato in
//      ANALISI_06_PROGETTO_SCRITTURA_VRAM.md. Una pagina da 4 KiB all'indirizzo fisico 0x01000000:
//      controlli preliminari, salvataggio, motivo A via BAR1, motivo ~A via PRAMIN, ripristino
//      dell'originale, controllo delle pagine vicine. Pubblica solo gli esiti ("PS-wr-*").
//      Senza -ppostwr la 0.5.0 si comporta come la 0.4.0.
//   9. (novità 0.6.0) dopo il POST, SOLO LETTURE: tabella dei dispositivi PTOP (0x022700-0x0227fc) e
//      stato della FIFO (PBDMA, runlist, USERD, interrupt, PCCSR dei primi 16 canali), pubblicati come
//      "PS-ptop" e "PS-fifo-regs" (dati grezzi, decodificati a parte). Serve a scegliere runlist e
//      PBDMA per il primo comando alla GPU (ANALISI_07_PRIMO_COMANDO_GPU.md).
//  10. (novità 0.7.0) SOLO con il boot-arg -ppostcmd: primo comando alla GPU, progettato in
//      ANALISI_08_PROGETTO_TEST12_COMANDO.md. Canale 0 in un TSG sulla runlist 5 (copy engine LCE2,
//      PBDMA 2), tabelle delle pagine Pascal con mappatura identica di 11 pagine a 16 MiB, un solo
//      GPFIFO con un semaphore release dell'host (nessun firmware). Interrupt della GPU lasciati spenti:
//      tutto in polling. Smontaggio e ripristino della VRAM comunque vada. Esiti in "PS-cmd-*".
//      (0.8.0, dopo il Test 12) accende il copy engine LCE2 in PMC_ENABLE (bit 21 = indice di reset
//      PTOP, come nvkm_mc_enable) e lo rimette com'era alla fine; corregge l'attesa TLB (nouveau aspetta
//      0x100c80 & 0x00ff0000 DIVERSO da zero); controlla che la runlist 5 non sia bloccata (0x002630).
//  11. (novità 0.9.0) SOLO con il boot-arg -ppostce: prima copia di VRAM fatta dal copy engine LCE2,
//      progettata in ANALISI_09_PROGETTO_TEST14_COPY_ENGINE.md. Stesso canale del Test 13 con 13 pagine
//      mappate; SET_OBJECT PASCAL_DMA_COPY_B (0xC1B5) sul sottocanale 4, copia di 4 KiB da 0x0100B000 a
//      0x0100C000 con LAUNCH_DMA 0x38E e semaphore del motore. Esiti in "PS-ce-*". cmdTest invariato.
//  12. (novità 0.10.0, ANALISI_10) SOLO con -ppostq: coda di 5 voci GPFIFO con kick in due tempi e 4 copie
//      da 512 KiB in VRAM, con timestamp dei semaphore (velocità). Esiti in "PS-q-*".
//  13. (novità 0.10.0, ANALISI_10) SOLO con -ppostsys: copia di 512 KiB dalla RAM del Mac alla VRAM e
//      ritorno (buffer contiguo, indirizzo da IODMACommand, PTE di sistema coerente). Esiti in "PS-sys-*".
//      cmdTest e ceTest invariati.
//  14. (novità 0.11.0, ANALISI_12) SOLO con -ppostgr: ricognizione di SEC2 e GR senza firmware. Accende per un
//      momento GR e SEC2 in PMC_ENABLE, legge firma prod/debug, stato dei falcon, topologia GPC/TPC, VPR/WPR,
//      poi li rimette in reset. Esiti in "PS-gr-*". I test precedenti sono invariati.
//  15. (novità 0.12.0, ANALISI_13) SOLO con -ppostscrub: esegue lo scrubber VPR firmato NVIDIA
//      (linux-firmware nvidia/gp102/nvdec/scrubber.bin, incorporato da build_12.sh) sul falcon NVDEC con la
//      firma di produzione, come gp102_fb_vpr_scrub di nouveau. Esiti in "PS-scrub-*".
//  16. (novità 0.13.0, ANALISI_14 fase 1) user client per pascalctl: le prove 8 e 10-15 si possono lanciare
//      dopo il login con "sudo pascalctl test <nome>" (solo root, un client, una prova per volta), senza
//      riavviare. All'avvio il comportamento è quello della 0.12.0. Esiti in "PS-ctl-*" e nelle "PS-*" di ogni prova.
//  17. (novità 0.14.0, ANALISI_15 fase 2) pascalctl fw: firmware NVIDIA caricati dal programma, accettati solo se
//      dimensione e SHA-256 coincidono con firmware/SHA256_01.txt (tabella incorporata). pascalctl reset: GPU spenta
//      e riaccesa con DGPU._OFF/_ON (SSDT di test), stato PCI salvato/ripristinato, nuovo POST. Esiti in "PS-reset-*".
//      La VBIOS resta in memoria dopo l'avvio (serve al reset).
//  18. (novità 0.15.0, ANALISI_16) pascalctl wpr: pacchetto WPR (src/acr/costruisci_wpr_01.py), accettato solo con le
//      firme dei file *_sig caricati. pascalctl test acr (o -ppostacr): ombra a 0x02000000, ACR HS (acr/ucode_load,
//      firma di produzione) caricato via PIO su SEC2, WPR a 0x02040000, poi avvio dell'RTOS di SEC2 e lettura del
//      messaggio di init. SEC2 resta acceso: si torna allo stato iniziale con pascalctl reset. Esiti in "PS-acr-*".
//  19. (novità 0.16.0, TEST_21/RISULTATI_01) test acr = variante B come nouveau: bootloader acr/bl in cima alla IMEM,
//      descrittore flcn_bl_dmem_desc_v1, immagine dell'ACR in VRAM (0x02110000) letta via DMA attraverso blocco istanza
//      e VMM nostri legati a SEC2 (gm200_flcn_bind_inst). La variante A (PIO, 0.15.0) resta come test acr-pio.
//  20. (novità 0.17.0, TEST_22/RISULTATI_01) pascalctl acr-cfg <flag>: descrittore e ambiente dell'ACR configurabili
//      (bit 0 descrittore come nvgpu gp106; bit 1 blob nel descrittore nouveau; bit 2 init FB come gm200_fb_init).
//      Dopo l'ACR legge i TRACEPC del falcon (gm200_flcn_tracepc) e i registri FB/MMU.
//  21. (novità 0.18.0, TEST_25/RISULTATI_01) altri flag di acr-cfg, dalle differenze con la traccia di nouveau:
//      bit 3 tutti i motori accesi (PMC 0xffffffff, poi reset di SEC2 via PMC); bit 4 init FB corretta (pagine da
//      128 KiB, 0x100cc4 = 0x40000, 0x100c80 |= 0x1800); bit 5 LTC (ZBC azzerate); bit 6 ombra/WPR in cima alla VRAM
//      (0xFFE00000/0xFFE40000, via PRAMIN); bit 7 immagine dell'ACR in RAM a VA 0; bit 8 0x087014 = 0xffffffff.
//      TRACEPC corretti (indice = sp).
//  22. (novità 0.19.0, ANALISI_18) pascalctl test fecs (o -ppostfecs): ACR, reset e init di GR dalla traccia di nouveau
//      (gr_init_01.h), BOOTSTRAP_FALCON di FECS e GPCCS a SEC2, avvio e domande a FECS. Esiti in "PS-fecs-*".
//  23. (novità 0.20.0, ANALISI_27) pascalctl test golden (o -ppostgolden): dopo test fecs genera il contesto golden con
//      gli stessi indirizzi virtuali della traccia (gr_golden_01.h) e lo confronta con quello di nouveau. "PS-golden-*".
//  24. (novità 0.21.0, ANALISI_28) pascalctl test grch (o -ppostgrch): dopo il golden, canale sulla runlist 0 e semaforo
//      scritto dalla classe compute 0xC1C0. "PS-grch-*". Il golden elenca fino a 40 parole diverse.
//  25. (novità 0.22.0, ANALISI_29) pascalctl test cp (o -ppostcp): sullo stesso canale lancia il primo programma compute
//      (gr_compute_01.h), che scrive un valore in VRAM. "PS-cp-*".
//  26. (novità 0.23.0, ANALISI_30) pascalctl test mt (o -ppostmt): 16384 thread compute, R[i] = A[i]*B[i] + 1 (gr_mt_01.h),
//      confronto di ogni risultato. "PS-mt-*".
//  27. (novità 0.24.0, ANALISI_31) sessione di calcolo: pascalctl cp-apri / cp-lancia / cp-stato / cp-chiudi. Il canale
//      resta attivo e i lavori (.pjob) si lanciano uno dopo l'altro; QMD costruito dal kext, limiti, tabelle isolate
//      (solo VRAM, niente RAM del Mac). "PS-job-*".
//  28. (novità 0.25.0, ANALISI_32 A) parametri dei lavori nel buffer costante 0 (fino a 4 KiB, sola lettura), temperatura
//      della GPU in sola lettura (0x020460, gp100_temp_get) con limite 85/80 gradi per i nuovi lavori.
//  29. (novità 0.26.0, ANALISI_32 B) copia veloce con LCE2 su un canale e una VMM separati (chid 1, runlist 5): i dati dei
//      lavori passano da un buffer di RAM di 4 MiB; dati fino a 64 MiB (.pjob versione 2, VA 0x1000000); fault letti
//      durante l'attesa. La VMM dei programmi compute continua a non contenere pagine di RAM.
//
// Boot-arg:
//   -ppost         abilita il kext (altrimenti non fa niente)
//   -ppostnopreos  salta il passo 4
//   -ppostwr       abilita il passo 8 (scrittura e ripristino di una pagina VRAM)
//   -ppostcmd      abilita il passo 10 (primo comando alla GPU)
//   -ppostce       abilita il passo 11 (copia di VRAM con il copy engine)
//   -ppostq        abilita il passo 12 (coda di comandi, Test 15)
//   -ppostsys      abilita il passo 13 (copie RAM <-> VRAM, Test 16)
//   -ppostgr       abilita il passo 14 (ricognizione SEC2/GR, Test 17)
//   -ppostscrub    abilita il passo 15 (scrubber della VPR, Test 18)

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/version.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

extern "C" {
#include <mach/mach_types.h>
#include <sys/proc.h>
}
extern "C" int task_pid(task_t task);

#define PSLOG(fmt, ...) IOLog("PascalGPU: " fmt "\n", ##__VA_ARGS__)

extern "C" kern_return_t _start(kmod_info_t *ki, void *d);
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
// 0.27.0: lavori .pjob versione 3 = versione 2 con la firma SHA-256 su intestazione (campo firma a zero), codice e parametri;
// i dati NON sono firmati. Firma verificata prima di copiare i dati. Versioni 1 e 2 invariate. Tempi interni PS-job-*-us.
// 0.28.0 (ANALISI_33): lavori versione 4 = versione 3 + IOFF (byte 104) e FLAGS (byte 108, deve essere 1 = conserva):
// la zona dati della sessione NON si azzera tra un lavoro e l'altro; si scrivono solo INIT byte a IOFF (multipli di 4 KiB);
// OLEN puo' essere 0. cp-apri azzera una volta tutti i 64 MiB. Nuovi tempi PS-job-map/setup/wait/total-us.
// 0.29.0 (Test 41: la mappa della BAR1 costava ~5 ms a lavoro): BAR1 mappata una volta all'apertura della sessione
// (fJobMap), usata dai lavori e rilasciata da cp-chiudi, reset e stop. Senza mappa (non riuscita) si torna a quella per lavoro.
// 0.30.0 (ANALISI_36 strada D, Test 51): comando reg-leggi (selettore 10) in SOLA LETTURA: legge fino a 1024 registri BAR0
// consecutivi, solo dentro le zone di PMC, PTIMER, GPIO/PMGR, PTHERM, PMU (senza le porte IMEM/DMEM), anello PRIV e PTRIM
// (PLL e contatori delle frequenze). Nessuna scrittura: serve solo a vedere se i registri delle frequenze sono leggibili.
extern "C" { KMOD_EXPLICIT_DECL(org.pascalgpu.PascalGPU, "0.30.0", _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *, void *) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *, void *)  { return KERN_SUCCESS; }

// --- registri BAR0 (nouveau) ---
static constexpr uint32_t NV_PMC_BOOT_0     = 0x000000;
static constexpr uint32_t NV_PMC_ENABLE     = 0x000200;
static constexpr uint32_t NV_PTIMER_TIME_0  = 0x009400;
static constexpr uint32_t NV_DEVINIT_STATUS = 0x02240c; // bit 1 = POST eseguito
static constexpr uint32_t NV_TOP_FBPA_COUNT = 0x02243c;
static constexpr uint32_t NV_PFB_MMU_LOCAL_MEMORY_RANGE = 0x100ce0;
static constexpr uint32_t NV_PFBPA_AMOUNT   = 0x90020c; // MB per FBPA, passo 0x4000
static constexpr uint32_t NV_PFBPA_STRIDE   = 0x4000;

// --- falcon PMU, base 0x10a000 (falcon/gm200.c, falcon/gp102.c, devinit/gm200.c) ---
static constexpr uint32_t PMU = 0x10a000;
static constexpr uint32_t FLCN_IRQMCLR  = PMU + 0x014;
static constexpr uint32_t FLCN_MAILBOX  = PMU + 0x040;  // devinit: 0x5000 prima dell'avvio, bit 0x2000 = finito
static constexpr uint32_t FLCN_IRQDEST  = PMU + 0x048;
static constexpr uint32_t FLCN_HWCFG_ID = PMU + 0x084;  // nouveau ci scrive PMC_BOOT_0
static constexpr uint32_t FLCN_CPUCTL   = PMU + 0x100;
static constexpr uint32_t FLCN_BOOTVEC  = PMU + 0x104;
static constexpr uint32_t FLCN_DMACTL   = PMU + 0x10c;  // bit 1-2: scrubbing della memoria in corso
static constexpr uint32_t FLCN_IMEMC    = PMU + 0x180;
static constexpr uint32_t FLCN_IMEMD    = PMU + 0x184;
static constexpr uint32_t FLCN_IMEMT    = PMU + 0x188;
static constexpr uint32_t FLCN_DMEMC    = PMU + 0x1c0;
static constexpr uint32_t FLCN_DMEMD    = PMU + 0x1c4;
static constexpr uint32_t FLCN_ENGCTL   = PMU + 0x3c0;  // bit 0: reset del motore (gp102_flcn_reset_eng)

// --- bind delle BAR e finestra PRAMIN (header NVIDIA gm107/dev_bus.h, nouveau bar/gf100.c, instmem/nv50.c) ---
static constexpr uint32_t NV_PBUS_BAR0_WINDOW = 0x001700; // BASE 23:0 = indirizzo fisico >> 16, TARGET 25:24 (0 = VRAM)
static constexpr uint32_t NV_PBUS_BAR1_BLOCK  = 0x001704; // MODE bit 31: 0 = fisico (reset), 1 = virtuale
static constexpr uint32_t NV_PBUS_BIND_STATUS = 0x001710;
static constexpr uint32_t NV_PBUS_BAR2_BLOCK  = 0x001714;
static constexpr uint32_t NV_PFB_VPR_STATUS   = 0x100cd0; // nouveau gp102_fb_vpr_scrub_required: bit 0x10 = VPR bloccata
static constexpr uint32_t NV_PRAMIN           = 0x700000; // finestra da 1 MiB in BAR0
static constexpr uint32_t kPraminSize         = 0x100000;

// --- test di scrittura (novità 0.5.0, ANALISI_06) ---
static constexpr uint32_t kWrTarget = 0x01000000;   // 16 MiB: dentro BAR1, contenuto non deterministico tra Test 8 e 9
static constexpr uint32_t kWrPage   = 0x1000;
static constexpr uint32_t kWrWords  = kWrPage / 4;
static constexpr uint32_t kNoError  = 0xFFFFFFFFu;

// --- primo comando alla GPU (novità 0.7.0, ANALISI_08 §2-§3) ---
// 11 pagine a 16 MiB, indirizzo virtuale GPU = indirizzo fisico = offset in BAR1 (modo fisico)
static constexpr uint32_t kCmdBase   = 0x01000000;
static constexpr uint32_t kCmdPages  = 11;
static constexpr uint32_t kCmdSize   = kCmdPages * 0x1000;
static constexpr uint32_t kCmdInst   = kCmdBase + 0x0000;   // blocco istanza con RAMFC
static constexpr uint32_t kCmdPd3    = kCmdBase + 0x1000;
static constexpr uint32_t kCmdPd2    = kCmdBase + 0x2000;
static constexpr uint32_t kCmdPd1    = kCmdBase + 0x3000;
static constexpr uint32_t kCmdPd0    = kCmdBase + 0x4000;
static constexpr uint32_t kCmdPt     = kCmdBase + 0x5000;
static constexpr uint32_t kCmdUserd  = kCmdBase + 0x6000;
static constexpr uint32_t kCmdGpfifo = kCmdBase + 0x7000;   // 512 voci da 8 byte
static constexpr uint32_t kCmdPb     = kCmdBase + 0x8000;
static constexpr uint32_t kCmdRl     = kCmdBase + 0x9000;
static constexpr uint32_t kCmdSem    = kCmdBase + 0xA000;
static constexpr uint32_t kCmdChid   = 0, kCmdTsg = 0;
static constexpr uint32_t kCmdRunl   = 5, kCmdPbdma = 2, kCmdEngn = 5;   // LCE2 (Test 11)
static constexpr uint32_t kCmdPayload = 0xCAFE1234u;

static constexpr uint32_t NV_PFIFO_INTR      = 0x002100;
static constexpr uint32_t NV_PFIFO_USERD_BAR1 = 0x002254;   // nouveau: 0x10000000 | indirizzo BAR1 >> 12
static constexpr uint32_t NV_PFIFO_RL_BASE   = 0x002270;
static constexpr uint32_t NV_PFIFO_RL_SUBMIT = 0x002274;
static constexpr uint32_t NV_PFIFO_RL_INFO   = 0x002284;   // + runlist * 8, bit 20 = aggiornamento in corso
static constexpr uint32_t NV_PFIFO_RUNQ_MAP  = 0x002390;   // + pbdma * 4, maschera delle runlist servite
static constexpr uint32_t NV_PFIFO_PREEMPT   = 0x002634;
static constexpr uint32_t NV_PFIFO_ENGN_STAT = 0x002640;   // + motore * 8
static constexpr uint32_t NV_PFIFO_RUNQ_STAT = 0x003080;   // + pbdma * 4, 0xe000 = occupata
static constexpr uint32_t NV_PPBDMA_INTR     = 0x040108;   // + pbdma * 0x2000
static constexpr uint32_t NV_PPBDMA_13C      = 0x04013c;   // + pbdma * 0x2000
static constexpr uint32_t NV_PCCSR_INST      = 0x800000;   // + chid * 8
static constexpr uint32_t NV_PCCSR_CTRL      = 0x800004;   // + chid * 8: 0x400 start, 0x800 stop
static constexpr uint32_t NV_MMU_CTRL        = 0x100c80;
static constexpr uint32_t NV_MMU_INV_PDB     = 0x100cb8;
static constexpr uint32_t NV_MMU_INV_TRIGGER = 0x100cbc;
static constexpr uint32_t NV_MMU_INV_PDB_HI  = 0x100cec;
static constexpr uint32_t NV_PFIFO_RL_BLOCK  = 0x002630;   // BIT(runlist) = runlist bloccata (gk104_runl_block)
static constexpr uint32_t kCmdEngnPmc        = 1u << 21;   // PTOP: LCE2 reset 21 -> nvkm_top_reset = BIT(21)

static constexpr uint32_t gp100Pde(uint32_t table) { return (table >> 4) | (1u << 1); }   // aperture VRAM
static constexpr uint32_t gp100Pte(uint32_t page)  { return (page >> 4) | 1u; }           // VALID, aperture VRAM 0

// --- copia di VRAM con il copy engine LCE2 (novità 0.9.0, ANALISI_09) ---
// Stesse strutture del Test 13 nelle prime 11 pagine, più sorgente e destinazione.
static constexpr uint32_t kCePages   = 13;
static constexpr uint32_t kCeSize    = kCePages * 0x1000;
static constexpr uint32_t kCeSemHost = kCmdBase + 0xA000;   // semaphore dell'host (come il Test 13)
static constexpr uint32_t kCeSemCe   = kCmdBase + 0xA010;   // semaphore rilasciato dal copy engine
static constexpr uint32_t kCeSrc     = kCmdBase + 0xB000;
static constexpr uint32_t kCeDst     = kCmdBase + 0xC000;
static constexpr uint32_t kCeWords   = 0x1000 / 4;
static constexpr uint32_t kCeClass   = 0xC1B5;              // PASCAL_DMA_COPY_B (nouveau gp102_ce)
static constexpr uint32_t kCeSubc    = 4;                   // nouveau: NvSubCopy
static constexpr uint32_t kCePayload = 0xC1B5600Du;
static constexpr uint32_t kCeDstFill = 0xDEADBEEFu;
// LAUNCH_DMA (clc1b5.h): NON_PIPELINED 2 | FLUSH 1<<2 | SEMAPHORE ONE_WORD 1<<3 | SRC PITCH 1<<7 |
// DST PITCH 1<<8 | MULTI_LINE 1<<9; interrupt nessuno, indirizzi virtuali. nouveau usa 0x386 senza semaphore.
static constexpr uint32_t kCeLaunch  = 0x2u | (1u << 2) | (1u << 3) | (1u << 7) | (1u << 8) | (1u << 9);
static_assert(kCeLaunch == 0x38E, "LAUNCH_DMA");
static constexpr uint32_t kCeRegBase      = 2 * 0x80;       // gp100_ce_intr: base = istanza * 0x80, LCE2
static constexpr uint32_t NV_CE_INTR_MASK = 0x10440c;       // + kCeRegBase
static constexpr uint32_t NV_CE_INTR      = 0x104410;       // + kCeRegBase: 1 blockpipe, 2 nonblockpipe, 4 launcherr
static constexpr uint32_t NV_CE_LAUNCHERR = 0x104418;       // + kCeRegBase: codice 3:0
static constexpr uint32_t NV_PFIFO_MMU_FAULT_ID = 0x00259c; // gf100_fifo_intr_mmu_fault: un bit per unità
static constexpr uint32_t NV_PFIFO_FAULT_INFO   = 0x002800; // + unità * 0x10 (gp100_fifo_intr_mmu_fault_unit)
static constexpr uint32_t kCeFaultUnit = 27;                // PTOP (Test 11): fault id di LCE2
static constexpr uint32_t kEngnCount   = 9;                 // stato motori 0..8 (punto aperto: indice di 0x002640)
static constexpr uint32_t pbHdr(uint32_t subc, uint32_t mthd, uint32_t n) {   // metodo incrementale
    return 0x20000000u | (n << 16) | (subc << 13) | (mthd >> 2);
}
static_assert(pbHdr(0, 0x10, 4) == 0x20040004 && pbHdr(4, 0x000, 1) == 0x20018000 &&
              pbHdr(4, 0x240, 3) == 0x20038090 && pbHdr(4, 0x400, 8) == 0x20088100 &&
              pbHdr(4, 0x300, 1) == 0x200180C0, "intestazioni del pushbuffer (ANALISI_09 §3)");

// --- coda di comandi e copie RAM <-> VRAM (novità 0.10.0, ANALISI_10) ---
static constexpr uint32_t kChPages = 15;                    // strutture: le 13 pagine del Test 14 + PT2 + PT3
static constexpr uint32_t kChSize  = kChPages * 0x1000;
static constexpr uint32_t kChPt2   = kCmdBase + 0xD000;     // PD0[9]:  VA 0x01200000-0x013FFFFF
static constexpr uint32_t kChPt3   = kCmdBase + 0xE000;     // PD0[10]: VA 0x01400000-0x015FFFFF
static constexpr uint32_t kChSlots = 5;                     // semaphore a 16 byte: kCmdSem + k * 0x10
static constexpr uint32_t kHostPayload = 0x51500000u;       // slot 0, semaphore dell'host (T0)
// LAUNCH_DMA come nouveau (0x386) con SEMAPHORE_TYPE = RELEASE_FOUR_WORD (2 << 3): valore + timestamp
static constexpr uint32_t kChLaunch4 = 0x2u | (1u << 2) | (2u << 3) | (1u << 7) | (1u << 8) | (1u << 9);
static_assert(kChLaunch4 == 0x396, "LAUNCH_DMA a quattro parole");
static constexpr uint32_t kQSrc = 0x01200000, kQDst = 0x01400000;   // Test 15: 2 MiB ciascuna (PT2, PT3)
static constexpr uint32_t kQBytes = 0x200000, kQChunk = 0x80000, kQCopies = 4;
static constexpr uint32_t kSysBuf = 0x100000, kSysHalf = 0x80000;   // Test 16: buffer di 1 MiB nella RAM
static constexpr uint32_t kSysVaH0 = 0x01100000, kSysVaH1 = 0x01180000;   // PT voci 256-511
static constexpr uint32_t kSysV = 0x01200000;               // 512 KiB di VRAM (PT2 voci 0-127)
static constexpr uint32_t kPteSys = 0xD;                    // VALID | APERTURE 2 (sistema coerente) | VOL
static constexpr uint64_t kPteVram = 0x1ull;                // VALID | APERTURE 0 (GDDR5 VRAM, L2 cached)
static constexpr uint32_t kFill = 0xDEADBEEFu;
static constexpr uint32_t semSlot(uint32_t k) { return kCmdSem + k * 0x10; }
static constexpr uint32_t slotPayload(uint32_t k) { return k ? (0xC1B50000u | k) : kHostPayload; }
static constexpr uint32_t qPat(uint32_t j) { return j * 0x9E3779B1u + 0x1C8D0000u; }
static_assert(((kSysVaH0 >> 12) & 0x1ff) == 256 && ((kSysV >> 21) & 0xff) == 9 && ((kQDst >> 21) & 0xff) == 10,
              "indici delle tabelle (ANALISI_10 §2)");

static constexpr uint32_t kRomChunk = 0x1000, kRomMax = 0x30000;
static constexpr uint8_t  kAppPreOs = 0x01, kAppDevinit = 0x04;

// descrittore di un'app PMU della VBIOS (nouveau nvbios_pmuR)
// 0.40.0 (P4): native VM limits (see specs/p4-gpu-vm-push.md)
static constexpr uint32_t kNvPool = 0x0C000000, kNvPoolEnd = 0x0E000000;          // PD0/PT tables in VRAM, never mapped in a VMM
static constexpr uint64_t kNvVaLo = 0x100000000ull, kNvVaHi = 0x1000000000ull;     // user VA [4 GiB, 64 GiB)
static constexpr uint64_t kNvBoMax = 256ull << 20, kNvTotalMax = 2ull << 30;
static constexpr uint32_t kNvBoSlots = 4096, kNvMapSlots = 16384, kNvSegMax = 64, kNvInflight = 30;
// Device-local GDDR5 VRAM BO arena:
//   2 GiB parts (MX350): [256 MiB, 2016 MiB) = 1760 MiB (safe above kNvPoolEnd=224 MiB, below WPR=2046 MiB)
//   3 GiB parts (GTX 1050 3GB, 0.46.40): additionally spans the second window [2048 MiB, 3040 MiB) = +992 MiB
//   (chunk index >= kNvVramSplit maps to 0x80000000 + ...). The 32 MiB firmware window [2016 MiB, 2048 MiB)
//   (PMU inst 0x7F800000, WPR/acr 0x7FE00000) and the top 32 MiB [3040 MiB, 3072 MiB) stay untouched.
static constexpr uint64_t kNvVramBase = 0x10000000ull, kNvVramEnd = 0x7E000000ull, kNvVramChunk = 0x10000ull;
static constexpr uint64_t kNvVram3GBase = 0x80000000ull, kNvVram3GEnd = 0xBE000000ull;
static constexpr uint32_t kNvVramSplit = (uint32_t)((kNvVramEnd - kNvVramBase) / kNvVramChunk);       // 28160 chunks = 1760 MiB
static constexpr uint32_t kNvVramChunks3G = (uint32_t)((kNvVram3GEnd - kNvVram3GBase) / kNvVramChunk); // 15872 chunks = 992 MiB
static constexpr uint32_t kNvVramChunks = kNvVramSplit + kNvVramChunks3G;                              // 44032 chunks = 2752 MiB (bitmap max)
static inline uint64_t nvVramChunkPhys(uint32_t c) {
    return c < kNvVramSplit ? kNvVramBase + (uint64_t)c * kNvVramChunk
                            : kNvVram3GBase + (uint64_t)(c - kNvVramSplit) * kNvVramChunk;
}
// 0.42.0: native clients with their own address space; PD1 entries of [kNvVaLo, kNvVaHi); pool tables
static constexpr uint32_t kNvClients = 32, kNvPd1Lo = 8, kNvPd1Hi = 128, kNvPoolTables = (kNvPoolEnd - kNvPool) / 0x1000;
static constexpr uint32_t kNvMaxUserClients = 64;
static constexpr uint32_t kNvHoldMs = 2000, kNvStallMs = 10000, kNvSwitchMs = 20;
static constexpr uint32_t kNvTrailer = 0xc00, kNvSemOff = 0x40;                     // kGcPb trailer slots, kGcSem fence

struct VSave { uint32_t base, size; uint32_t *buf; };      // area di VRAM salvata prima di un test
struct ChDiag { uint32_t pfifo, fault, ceIntr, launchErr; };

struct PmuApp {
    uint32_t init_addr_pmu, args_addr_pmu;
    uint32_t boot_addr, boot_addr_pmu, boot_size;
    uint32_t code_addr, code_addr_pmu, code_size;
    uint32_t data_addr, data_addr_pmu, data_size;
};

class PascalGPU : public IOService {
    OSDeclareDefaultStructors(PascalGPU)

    IOPCIDevice *fPci  = nullptr;
    IOMemoryMap *fBar0 = nullptr;
    IOMemoryMap *fBar1 = nullptr;
    IOMemoryMap *fJobMap = nullptr;                         // 0.29.0: BAR1 per i lavori, finché la sessione è aperta
    volatile uint8_t *fMmio = nullptr;
    uint32_t fBar0Len = 0;
    OSData *fRom = nullptr;

    uint32_t rd32(uint32_t off) const {
        if (!fMmio || off + 4 > fBar0Len) return 0xFFFFFFFFu;
        return *(volatile uint32_t *)(fMmio + off);
    }
    void wr32(uint32_t off, uint32_t v) {
        if (!fMmio || off + 4 > fBar0Len) return;
        *(volatile uint32_t *)(fMmio + off) = v;
    }
    void mask32(uint32_t off, uint32_t m, uint32_t v) { wr32(off, (rd32(off) & ~m) | v); }
    void put32(const char *key, uint32_t v) { setProperty(key, v, 32); }

    // lettura dalla VBIOS: oltre la fine restituisce zeri (nouveau legge parole intere anche a fine tabella)
    uint32_t romLen() const { return fRom ? fRom->getLength() : 0; }
    uint8_t rom8(uint32_t o) const { return o < romLen() ? ((const uint8_t *)fRom->getBytesNoCopy())[o] : 0; }
    uint16_t rom16(uint32_t o) const { return (uint16_t)(rom8(o) | (rom8(o + 1) << 8)); }
    uint32_t rom32(uint32_t o) const { return (uint32_t)rom16(o) | ((uint32_t)rom16(o + 2) << 16); }

    bool readVbios();
    IOACPIPlatformDevice *acpiPowerDevice(const char **source = nullptr);
    bool findBitToken(char id, uint8_t *ver, uint16_t *size, uint16_t *ptr) const;
    bool findPmuApp(uint8_t type, PmuApp *app) const;
    bool resetPmu();
    void pmuCode(uint32_t pmu, uint32_t img, uint32_t len, bool sec);
    void pmuData(uint32_t pmu, uint32_t img, uint32_t len);
    uint32_t pmuArgs(uint32_t argp, uint32_t argi);
    void pmuExec(uint32_t init_addr);
    bool loadApp(const PmuApp &app);
    bool runDevinit();
    void runPreOs();
    void report(const char *prefix);
    void probeBar1();
    void reportBarBinds();
    void compareSample(uint32_t index, uint32_t offset, volatile const uint8_t *bar1);
    void praminWindow(uint32_t phys) {
        wr32(NV_PBUS_BAR0_WINDOW, (phys & ~(kPraminSize - 1)) >> 16);   // TARGET 0 = VRAM
        (void)rd32(NV_PBUS_BAR0_WINDOW);
    }
    uint32_t praminRd(uint32_t phys) const { return rd32(NV_PRAMIN + (phys & (kPraminSize - 1))); }
    void praminWr(uint32_t phys, uint32_t v) { wr32(NV_PRAMIN + (phys & (kPraminSize - 1)), v); }
    void writeTest(volatile uint8_t *bar1, bool cmpOk);
    void reportFifo();
    bool waitReg(uint32_t reg, uint32_t mask, bool wantSet, uint32_t timeoutUs);
    void cmdTest(volatile uint8_t *bar1, bool cmpOk);
    void ceTest(volatile uint8_t *bar1, bool cmpOk);
    void engnStatus(const char *key);
    // 0.10.0 (ANALISI_10)
    volatile uint32_t *fV = nullptr;                        // BAR1 in modo fisico: offset = indirizzo VRAM
    void vW(uint32_t a, uint32_t v) { fV[a / 4] = v; }
    uint32_t vR(uint32_t a) const { return fV[a / 4]; }
    void putK(const char *p, const char *n, uint32_t v);
    void strK(const char *p, const char *n, const char *s);
    bool vSave(VSave &s);
    bool vRestore(VSave &s);
    const char *chPrecheck(bool cmpOk);
    void ptSet(uint32_t pt, uint32_t idx, uint64_t addr, uint64_t flags);
    // GP107 uses one 4-KiB PT per 2-MiB VA chunk.  Keep the chunk selection
    // explicit for golden/context/channel mappings; using kGdPt directly
    // aliases VA chunks 1/2 into chunk 0 and stalls at the GR kick.
    void gdPtSet(uint32_t va, uint64_t pa, uint32_t flags);
    uint64_t gdPtGet(uint32_t va) const;
    void chBuild();
    uint32_t pbSeg0(uint32_t at);
    uint32_t pbCopy(uint32_t at, uint32_t slot, uint32_t src, uint32_t dst, uint32_t lines);
    void gpEntry(uint32_t i, uint32_t seg, uint32_t words);
    bool chTablesOk();
    bool chStart(const char *p, bool *tlbOk);
    bool chKick(uint32_t put, uint32_t first, uint32_t last, uint32_t *waitedUs);
    uint64_t semTs(uint32_t k);
    void putSpan(const char *p, const char *name, uint32_t a, uint32_t b, uint32_t bytes);
    void chDiag(const char *p, bool started, ChDiag *d);
    bool chStop(const char *p, uint32_t savedPmc, uint32_t savedUserd);
    void qTest(volatile uint8_t *bar1, bool cmpOk);
    void sysTest(volatile uint8_t *bar1, bool cmpOk);
    void grRecon();   // 0.11.0 (ANALISI_12)
    void scrubTest(); // 0.12.0 (ANALISI_13)
    // 0.13.0 (ANALISI_14): comandi da pascalctl
    const char *fCmdFlag = nullptr;     // prova richiesta dal comando in corso
    uint32_t fCmdSeq = 0;
    IOLock *fCmdLock = nullptr;
    volatile SInt32 fClientOpen = 0;                        // 0.42.0: number of open user clients
    bool testEnabled(const char *flag) const;
public:
    IOReturn runCommand(uint32_t id, uint64_t *seqOut);
    void status(uint64_t out[5]);
    bool claimClient();
    void releaseClient();
    // 0.14.0 (ANALISI_15)
    IOReturn fwLoad(const uint8_t *data, uint32_t len, uint64_t *slotOut);
    uint64_t fwMask() const;
    IOReturn resetGpu();
    void status7(uint64_t out[7]);
    // 0.15.0 (ANALISI_16)
    IOReturn wprLoad(const uint8_t *data, uint32_t len);
    IOReturn cpOpen(uint64_t out[2]);
    IOReturn cpRun(const uint8_t *inl, IOMemoryDescriptor *imd, uint64_t len, uint8_t *outInl, IOMemoryDescriptor *omd, uint64_t resLen, uint64_t out[4]);
    IOReturn cpClose(uint64_t out[1], bool admin, uint32_t self);
    void cpStatus(uint64_t out[4]);
    IOReturn regRead(uint32_t off, uint32_t n, uint32_t *out);   // 0.30.0: sola lettura, zone ammesse
    void setAcrCfg(uint32_t f) {
        int _av = 0; if (PE_parse_boot_argn("pga_acr_vram", &_av, sizeof _av) && _av && (f & 0x80u)) f &= ~0x80u;
        fAcrCfg = f;
        put32("PS-acr-cfg", f);
    }
    // V6.6: Read-only VIN/NAFLL/clock telemetry & opt-in PMU 580 LS RTOS bring-up
    void pmu580ReadTelemetry();
    IOReturn pmu580Op(uint32_t op, uint32_t arg, uint64_t out[4]);
private:
    OSData *fWpr = nullptr;
    uint32_t fAcrCfg = 0;                                   // bit 0 nvgpu, 1 blob, 2 FB 0.17, 3 PMC, 4 FB, 5 LTC, 6 WPR in cima, 7 RAM, 8 intr
    uint32_t fAcrBase = 0x02000000;                         // 0.18.0: ombra in uso; WPR = ombra + acrHalf
    uint32_t fAcrShadowBase = 0, fAcrWprBase = 0;           // 0.46.36: basi ombra/WPR registrate da acrTest
    mutable uint32_t fPraminWin = 0xffffffffu;              // V6.6: auto-sliding 1 MiB PRAMIN window cache
    IOBufferMemoryDescriptor *fAcrRam = nullptr;            // 0.18.0: immagine dell'ACR in RAM (bit 7)
    void praminEnsure(uint32_t a) {
        uint32_t win = a & ~(kPraminSize - 1);
        if (fPraminWin != win) {
            wr32(NV_PBUS_BAR0_WINDOW, win >> 16);
            (void)rd32(NV_PBUS_BAR0_WINDOW);
            fPraminWin = win;
        }
    }
    void sW(uint32_t a, uint32_t v) { if (fAcrCfg & 0x40) { praminEnsure(a); praminWr(a, v); } else vW(a, v); }
    uint32_t sR(uint32_t a) { if (fAcrCfg & 0x40) { praminEnsure(a); return praminRd(a); } return vR(a); }
    // V6.6: PMU 580 RTOS state (opt-in via selector 18; zero effect on default boot)
    bool fPmu580Ready = false;
    // First-pass GTX 1050 3GB (10de:1c91, GP107 6-SM 3+3 TPC) adaptation.
    // Enabled by default for 1c91; `pga_1c91=0` is a boot-arg kill switch.
    bool fGtx1050 = false;
    bool fVram3g = false;   // 0.46.40: 3 GiB arena enabled (GTX 1050 3GB); pga_vram3g=0 turns it off
    uint8_t fTpcNr[2] = { 2, 3 };
    uint32_t fGrCtxSize = 0, fGrZcullSize = 0, fGrPmSize = 0;
    static constexpr uint32_t kGrCtxMax = 0x70000u;
    uint32_t grMmioVal(uint32_t addr, uint32_t def) const {
        if (!fGtx1050) return def;
        switch (addr) {
        case 0x5030f4: return 0x4800u;       // gp102 attrib: bo GPC0 = alpha_nr_max * 6 TPC
        case 0x50b0e4: return 0x1800u;       // GPC1 alpha_nr * 3 TPC
        case 0x50b0f4: return 0x73bcu;       // GPC1 bo = 0x4800 + 0x2bbc
        case 0x419b04: return 0x800027deu;   // size 0x9f78*0x20 >> 7 for 6 TPC
        default: return def;
        }
    }
    uint32_t fPmu580CmdqOff[2] = { 0x200u, 0x8200u };
    uint32_t fPmu580MsgqOff = 0x10200u;
    uint32_t fPmu580DmemHeapOff = 0, fPmu580DmemHeapSz = 2048;
    uint8_t fPmu580Seq = 1;
    void pmu580VramWr(uint32_t phys, uint32_t v) { praminEnsure(phys); praminWr(phys, v); }
    uint32_t pmu580VramRd(uint32_t phys) { praminEnsure(phys); return praminRd(phys); }
    void pmu580VramWriteBytes(uint32_t phys, const void *src, uint32_t len);
    void pmu580VramReadBytes(uint32_t phys, void *dst, uint32_t len);
    bool pmu580BuildVmm();
    bool pmu580BindInst();
    bool pmu580LoadBl(uint32_t out[4]);
    bool pmu580LoadAppPio(const void *descRaw, uint32_t argsOff);
    IOReturn pmu580Boot(uint64_t out[4], bool skipSec2 = false);
    const char *pmu580AcrInitWpr();
    const char *pmu580AcrBootstrapGr();
    IOReturn pmu580Rpc(uint8_t qIdx, uint8_t unitId, uint8_t fn, uint8_t taskId,
                       void *rpcBuf, uint16_t rpcSize, bool inlineLayout, uint8_t *outStatus);
    IOReturn pmu580BoardObjSet(uint8_t unitId, uint32_t ssOff, const void *buf, uint32_t len,
                               uint8_t clsId, uint16_t scratchLen);
    IOReturn pmu580NafllInit(uint64_t out[4]);
    uint32_t pmu580ReadVcoreUv(uint32_t *outPeriod = nullptr, uint32_t *outDuty = nullptr, uint32_t *outPlm = nullptr);
    IOReturn pmu580SetVcoreUv(uint32_t targetUv, uint32_t *outAfterUv = nullptr);
    uint32_t mclkMeasureMhz();
    uint32_t mclkActiveFbpaMask();
    uint8_t  mclkRamcfgIndex();
    bool     mclkRunInitScript(uint32_t off, uint8_t strap, uint8_t groupCnt);
    bool     mclkInitShadowBanks(uint8_t strap);
    bool     mclkLoadPatram(uint8_t strap);
    IOReturn pmu580MclkControl(uint32_t targetMhz, uint64_t out[4]);
    bool     fMclkBanksInited = false;
    bool     fMclkPatramLoaded = false;
    bool     fMclkInDrampll = false;
    uint32_t fMclkHigh200 = 0;
    void    *fMclkBootSaved = nullptr;
    void    *fMclkBootCfg = nullptr;
    bool     fSleeping = false;
    uint32_t fS3WakeCount = 0;
    IOReturn pmu580RestorePreOs();
    void acrLtcInit();
    void cpMem();                                           // 0.22.0 (ANALISI_29)
    bool cpMemOk();
    void cpReport(const char *fail, const char *stage, bool launched);
    bool fMt = false;                                       // 0.23.0 (ANALISI_30): programma a molti thread
    uint32_t fMtThreads = 16384;                            // validated dispatch sizes exposed by the control API
    uint32_t fMtDiag = 0;                                   // 0=full MAD, 1=min-write, 2=thread-index, 3=data-read
    uint32_t mtInputA(uint32_t i) const;
    uint32_t mtInputB(uint32_t i) const;
    uint32_t mtExpected(uint32_t i) const;
    const char *mtDiagName() const;
    void mtReport(const char *fail, bool launched);
    // 0.24.0 (ANALISI_31): sessione di calcolo
    bool fOpening = false;                                  // apertura in corso (grchTest lascia il canale attivo)
    uint32_t fSession = 0;                                  // 0 chiusa, 1 aperta, 2 bloccata (serve reset)
    uint32_t fJobPut = 0, fJobSeq = 0, fJobDone = 0, fSavedUserd = 0;
    // 0.33.0: identity of the shader code already resident at kJbCode (verified by readback).
    bool fCodeValid = false; uint32_t fCodeLen = 0; uint8_t fCodeSha[32] = {};
    void jobMem();
    bool fHot = false;                                      // 0.25.0: sopra il limite di temperatura
    // 0.26.0 (ANALISI_32 B): canale di copia
    IOBufferMemoryDescriptor *fCxBuf = nullptr;
    IODMACommand *fCxDma = nullptr;
    uint32_t fCxPut = 0, fCxSeq = 0;
    bool fCxOn = false;
    const char *cxOpen();
    bool cxStop();
    bool cxCopy(uint32_t src, uint32_t dst, uint32_t bytes);
    int gpuTemp();                                          // gradi, -1 se il sensore non è valido
    bool jobErrors(char *t, uint32_t n);
    bool chanStop();
    void grchTest(bool cp);                                        // 0.21.0 (ANALISI_28)
    bool goldenTest();                                      // 0.20.0 (ANALISI_27)
    bool grWaitIdle();
    bool goldenMem();
    bool fecsWait(uint32_t okBit, uint32_t errBit, const char *name);
    bool fecsTest(bool acrOk);                              // 0.19.0 (ANALISI_18)
    const char *grInitTrace();
    const char *sec2Bootstrap(uint32_t id, const char *name, const char *domain = "fecs");  // 0.31.0: dominio chiavi
    const char *sec2BootstrapV1(uint32_t id, const char *name, const char *domain = "fecs");  // 0.46.36: ACR V1 (unita' 7)
    uint32_t fecsAsk(uint32_t data, uint32_t mthd, uint32_t timeoutUs);
    IOBufferMemoryDescriptor *fFlushPage = nullptr;         // 0.17.0: pagina di flush in RAM (0x100c10)
    void acrFbInit(bool full);
    void acrDiag(const char *p);
    int fwSlot(const char *name) const;
    void wprRange(uint32_t *start, uint32_t *limit);
    void acrTest(volatile uint8_t *bar1, bool cmpOk);
    bool acrVmmBuild(const uint8_t *img, uint32_t imgLen);
    const char *acrLoadB(const uint8_t *bl, uint32_t secCodeSz, uint32_t descOff, uint32_t *bindStat);
    OSData *fFw[32] = {};
    uint32_t fResetCount = 0;
    bool fGone = false;
    void vprInfo(const char *key);
    bool vprScrubRequired();
    // 0.40.0 (P4): native GPU VM + user pushbuffers on the GR channel
public:
    // 0.42.0: every native client (cid 1..kNvClients) has its own GPU address space; handles, mappings
    // and pushes are checked against the caller's cid
    // 0.46.0 (v7.0): Per-Client Hardware Channels + PFIFO Runlist (supports pga_hwch=1/2/16)
    uint32_t nvOpenCtx(bool isWindowServer = false);        // 0 = no free context
    IOReturn nvBoAlloc(uint32_t cid, uint64_t size, uint64_t flags, uint64_t out[2]);
    IOReturn nvBoImportHost(uint32_t cid, task_t task, uint64_t addr, uint64_t size, uint64_t flags, uint64_t out[2]);
    IOReturn nvBoFree(uint32_t cid, uint64_t handle);
    IOReturn nvBind(uint32_t cid, uint64_t handle, uint64_t off, uint64_t va, uint64_t size, uint64_t kind);
    IOReturn nvUnbind(uint32_t cid, uint64_t va, uint64_t size);
    IOReturn nvSubmit(uint32_t cid, const void *segs, uint32_t bytes, uint64_t out[1]);
    IOReturn nvWait(uint32_t cid, uint64_t seq, uint64_t tmoMs, uint64_t out[1]);
    IOMemoryDescriptor *nvBoMemory(uint32_t cid, uint32_t handle);   // retained, or nullptr
    void nvClientClosed(uint32_t cid);
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                  void *param1, void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;
private:
    // bound: some PTE of this BO may exist that no successful TLB invalidate has removed (0.41.0)
    struct NvBo { IOMemoryDescriptor *md; IODMACommand *dma; uint64_t size, vramPhys; uint32_t gen, maps, cid, vramStart, vramChunks; bool used, isVram, isImported, bound; };
    struct NvMap { uint64_t va, size, off; uint32_t bo, cid; int32_t prevCid, nextCid; bool used; };
    // 0.42.0: per-client address space = the PD0 tables behind PD1 entries [kNvPd1Lo, kNvPd1Hi).
    // 0.46.0 (v7.0): each hardware channel NvChan[0..kNvMaxHwCh-1] owns an independent INST_BLK,
    // PD3..PD0, GRCTX, Pool, Attrib, GPFIFO, USERD, PB, and Sem, scheduled by PFIFO Runlist 0.
    static constexpr uint32_t kNvMaxHwCh = 16;
    static constexpr uint32_t kNvChBase = 0x05100000;       // 15 extra GR channels * 2 MiB = 30 MiB (0x05100000..0x06EFFFFF in BAR1)
    static constexpr uint32_t kNvChStride = 0x00200000;
    struct NvChan {
        uint32_t chid = 0, tsg = 0;
        uint32_t inst = 0, pd3 = 0, pd2 = 0, pd1 = 0, pd0 = 0, pt = 0;
        uint32_t pb = 0, sem = 0, pool = 0, attrib = 0, ctx = 0, gpfifo = 0, userd = 0;
        uint32_t put = 0, seq = 0, cur = 0, stateCtx = 0, hold = 0;
        uint64_t holdStartNs = 0, holdIdleNs = 0, stallNs = 0, stallLastNs = 0;
        uint32_t refs = 0;
        bool     hwUp = false;
    };
    enum NvCtxState : uint8_t { kNvCtxFree = 0, kNvCtxActive = 1, kNvCtxFaulted = 2, kNvCtxClosing = 3 };
    struct NvCtx { bool used = false; uint8_t state = 0; uint8_t ch = 0; uint16_t faultCount = 0; uint32_t gen = 0; int32_t mapHead = -1; uint32_t pd0[kNvPd1Hi - kNvPd1Lo] = {}; };   // gen: fOpenGen of its last submit
    void nvMapLink(uint32_t cid, int32_t m) {
        int32_t h = fNvCtx[cid].mapHead;
        fNvMap[m].prevCid = -1; fNvMap[m].nextCid = h;
        if (h >= 0) fNvMap[h].prevCid = m;
        fNvCtx[cid].mapHead = m;
    }
    void nvMapUnlink(int32_t m) {
        if (!fNvMap[m].used) return;
        uint32_t cid = fNvMap[m].cid;
        int32_t p = fNvMap[m].prevCid, n = fNvMap[m].nextCid;
        if (p >= 0) fNvMap[p].nextCid = n; else if (cid && cid <= kNvClients) fNvCtx[cid].mapHead = n;
        if (n >= 0) fNvMap[n].prevCid = p;
        fNvMap[m].prevCid = -1; fNvMap[m].nextCid = -1; fNvMap[m].used = false;
        while (fNvMapHi > 0 && !fNvMap[fNvMapHi - 1].used) fNvMapHi--;
    }
    uint32_t fNvFaultCount = 0, fNvTempTick = 0;
    int fNvLastTempC = -999;
    NvBo *fNvBo = nullptr;
    NvMap *fNvMap = nullptr;
    NvCtx fNvCtx[kNvClients + 1] = {};
    uint32_t fNvPoolUsed[kNvPoolTables / 32] = {};
    NvChan fNvCh[kNvMaxHwCh] = {};
    uint32_t fNvRlCur = 0, fNvHwChActive = 0, fNvSwitchCount = 0;
    uint32_t fNvCur = 0, fNvStateCtx = 0;
    // 0.42.0 review: a client splitting one command buffer over several submits holds the channel
    // (flag bit 2) so no other context runs in between; fNvStallNs: since when the current context has
    // kept another one from switching in (a hung push fails the session closed after kNvStallMs)
    uint32_t fNvHold = 0;
    uint64_t fNvHoldStartNs = 0, fNvHoldIdleNs = 0, fNvStallNs = 0, fNvStallLastNs = 0;
    bool fCpOpening = false;
    uint64_t fNvTotal = 0;
    uint32_t fNvVramUsed[kNvVramChunks / 32] = {};
    uint32_t fNvVramChunks = kNvVramSplit;   // 0.46.40: runtime arena chunks (1760 MiB on 2 GiB parts, 2752 MiB on 3 GiB parts)
    uint32_t fNvVramRover = 0, fNvVramBoCount = 0, fNvMapHi = 0;
    uint64_t fNvKifCookie = 0;
    uint32_t fNvStatTick = 0, fNvLastStatMb = 0;
    uint64_t fNvVramTotal = 0;
    int nvVramAlloc(uint32_t nchunks);
    void nvVramFree(uint32_t start, uint32_t nchunks);
    uint32_t fNvSeq = 0, fNvGen = 0, fNvBoGen = 0, fOpenGen = 0, fNvUsedGen = 0;
    // 0.41.0: user PTEs may still be live in a channel that was not confirmed stopped. While set,
    // BO pages are parked in fNvQuar instead of being released; a verified power-off drains it.
    bool fNvMayUse = false;
    struct NvQuar { IOMemoryDescriptor *md; IODMACommand *dma; };
    NvQuar fNvQuar[64] = {};
    struct NvVramQuar { uint32_t start; uint32_t chunks; };
    NvVramQuar fNvVramQuar[64] = {};
    void nvRelease(uint32_t slot, bool safe);
    void nvDrainQuar();
    bool nvTables();
    void nvSync();
    bool nvVram();
    bool nvIdle(uint32_t tmoMs);
    bool nvChanIdle(NvChan &ch, uint32_t tmoMs);
    bool nvChanWaitIdleUnlocked(uint32_t cid, uint32_t tmoMs);
    bool nvTlb(uint32_t pd3 = 0);
    int nvSlot(uint32_t cid, uint64_t handle) const;
    uint32_t nvTable();
    void nvTableFree(uint32_t t);
    void nvCtxFree(uint32_t cid);
    void nvChanInitLayout();
    void nvChanPtSet(uint32_t ptBase, uint32_t va, uint32_t pa, uint32_t flags);
    bool nvRunlistCommit();
    bool nvChanEnsureHw(uint32_t chIdx);
    bool nvSwitch(NvChan &ch, uint32_t cid);
    void nvLivePd1(NvChan &ch, uint32_t cid);
    uint32_t nvPt(uint32_t cid, uint64_t va, bool alloc);
    void nvClear(uint32_t cid, uint64_t va, uint64_t size);
    void nvFail(const char *why);
    void nvFreeBo(uint32_t slot);

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long ordinal, IOService *whatDevice) override;
};

OSDefineMetaClassAndStructors(PascalGPU, IOService)

static bool bootFlag(const char *name) { int dummy = 0; return PE_parse_boot_argn(name, &dummy, sizeof dummy); }

bool PascalGPU::readVbios() {
    const char *source = nullptr;
    IOACPIPlatformDevice *acpi = acpiPowerDevice(&source);
    if (!acpi || acpi->validateObject("_ROM") != kIOReturnSuccess) {
        PSLOG("VBIOS: _ROM non disponibile");
        OSSafeReleaseNULL(acpi);
        return false;
    }
    fRom = OSData::withCapacity(kRomMax);
    if (!fRom) { acpi->release(); return false; }
    for (uint32_t off = 0; off < kRomMax; off += kRomChunk) {
        OSNumber *a0 = OSNumber::withNumber(off, 32), *a1 = OSNumber::withNumber(kRomChunk, 32);
        OSObject *params[2] = { a0, a1 };
        OSObject *res = nullptr;
        IOReturn err = (a0 && a1) ? acpi->evaluateObject("_ROM", &res, params, 2) : kIOReturnNoMemory;
        OSSafeReleaseNULL(a0); OSSafeReleaseNULL(a1);
        OSData *chunk = OSDynamicCast(OSData, res);
        bool good = err == kIOReturnSuccess && chunk && chunk->getLength() == kRomChunk;
        if (good) fRom->appendBytes(chunk);
        OSSafeReleaseNULL(res);
        if (!good) { PSLOG("VBIOS: _ROM(0x%x) fallito (0x%x)", off, err); break; }
    }
    bool ok = romLen() >= 0x1000 && rom8(0) == 0x55 && rom8(1) == 0xAA;
    PSLOG("VBIOS: %u KB, firma %s", romLen() >> 10, ok ? "ok" : "assente");
    acpi->release();
    return ok;
}

// Resolve the real Lenovo ACPI power companion without trusting a synthetic
// DGPU1000 service name.  The PCI device normally carries the companion as an
// object property; on some IORegistry revisions only its exact ACPI path is
// present, so resolve that path and finally walk the ACPI parent chain.
IOACPIPlatformDevice *PascalGPU::acpiPowerDevice(const char **source) {
    if (source) *source = nullptr;
    if (!fPci) return nullptr;
    IOACPIPlatformDevice *acpi = OSDynamicCast(IOACPIPlatformDevice, fPci->getProperty("acpi-device"));
    if (acpi) {
        acpi->retain();
        if (source) *source = "PCI provider acpi-device (Lenovo PEGP/GFX0)";
        return acpi;
    }
    OSString *path = OSDynamicCast(OSString, fPci->getProperty("acpi-path"));
    if (path && path->getCStringNoCopy()) {
        IORegistryEntry *entry = IORegistryEntry::fromPath(path->getCStringNoCopy());
        acpi = OSDynamicCast(IOACPIPlatformDevice, entry);
        if (acpi) {
            if (source) *source = "PCI acpi-path (Lenovo PEGP/GFX0)";
            return acpi; // fromPath returns a retained entry
        }
        if (entry) entry->release();
    }
    for (IORegistryEntry *entry = fPci->getParentEntry(gIOACPIPlane);
         entry; entry = entry->getParentEntry(gIOACPIPlane)) {
        acpi = OSDynamicCast(IOACPIPlatformDevice, entry);
        if (acpi) {
            acpi->retain();
            if (source) *source = "ACPI parent of PCI provider (Lenovo PEGP/GFX0)";
            return acpi;
        }
    }
    return nullptr;
}

bool PascalGPU::findBitToken(char id, uint8_t *ver, uint16_t *size, uint16_t *ptr) const {
    const uint8_t *p = (const uint8_t *)fRom->getBytesNoCopy();
    uint32_t len = romLen();
    for (uint32_t bit = 0; bit + 12 <= len; bit++) {
        if (p[bit] != 0xFF || p[bit + 1] != 0xB8 || p[bit + 2] != 'B' || p[bit + 3] != 'I' || p[bit + 4] != 'T') continue;
        uint8_t hdr = rom8(bit + 8), tsz = rom8(bit + 9), cnt = rom8(bit + 10);
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t t = bit + hdr + i * tsz;
            if (rom8(t) == (uint8_t)id) { *ver = rom8(t + 1); *size = rom16(t + 2); *ptr = rom16(t + 4); return true; }
        }
        return false;
    }
    return false;
}

// nouveau nvbios_pmuTe / pmuEe / pmuEp / pmuRm
bool PascalGPU::findPmuApp(uint8_t type, PmuApp *a) const {
    uint8_t ver; uint16_t size, ptr;
    if (!findBitToken('p', &ver, &size, &ptr) || ver != 2 || size < 4) return false;
    uint32_t tab = rom32(ptr);
    if (!tab || tab + 4 > romLen()) return false;
    uint8_t hdr = rom8(tab + 1), elen = rom8(tab + 2), cnt = rom8(tab + 3);
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t e = tab + hdr + i * elen;
        if (rom8(e) != type) continue;
        uint32_t d = rom32(e + 2);
        if (d + 0x30 > romLen()) return false;
        a->init_addr_pmu = rom32(d + 0x08);
        a->args_addr_pmu = rom32(d + 0x0c);
        a->boot_addr     = d + 0x30;
        a->boot_addr_pmu = rom32(d + 0x10) + rom32(d + 0x18);
        a->boot_size     = rom32(d + 0x1c) - rom32(d + 0x18);
        a->code_addr     = a->boot_addr + a->boot_size;
        a->code_addr_pmu = a->boot_addr_pmu + a->boot_size;
        a->code_size     = rom32(d + 0x20);
        a->data_addr     = d + 0x30 + rom32(d + 0x24);
        a->data_addr_pmu = rom32(d + 0x28);
        a->data_size     = rom32(d + 0x2c);
        // controlli che nouveau non fa: niente dimensioni assurde, tutto dentro la ROM
        bool sane = a->boot_size <= 0x10000 && a->code_size <= 0x10000 && a->data_size <= 0x10000 &&
                    a->code_addr + a->code_size <= romLen() && a->data_addr + a->data_size <= romLen();
        PSLOG("app PMU 0x%02x: boot 0x%x->0x%x (%u) code 0x%x->0x%x (%u) data 0x%x->0x%x (%u) init 0x%x args 0x%x%s",
              type, a->boot_addr, a->boot_addr_pmu, a->boot_size, a->code_addr, a->code_addr_pmu, a->code_size,
              a->data_addr, a->data_addr_pmu, a->data_size, a->init_addr_pmu, a->args_addr_pmu, sane ? "" : " NON VALIDA");
        return sane;
    }
    return false;
}

// nvkm_falcon_reset per gp102_pmu_flcn: gm200_flcn_disable, poi gm200_flcn_enable
bool PascalGPU::resetPmu() {
    auto resetEng = [this]() -> bool {          // gp102_flcn_reset_eng + gm200_flcn_reset_wait_mem_scrubbing
        mask32(FLCN_ENGCTL, 1, 1);
        IODelay(10);
        mask32(FLCN_ENGCTL, 1, 0);
        for (int i = 0; i < 100; i++) {         // 10 ms
            if (!(rd32(FLCN_DMACTL) & 0x6)) return true;
            IODelay(100);
        }
        PSLOG("reset PMU: scrubbing della memoria non finito (DMACTL 0x%08x)", rd32(FLCN_DMACTL));
        return false;
    };
    // disable
    mask32(FLCN_IRQDEST, 0x3, 0);
    wr32(FLCN_IRQMCLR, 0xffffffff);
    if (!resetEng()) return false;
    // enable
    if (!resetEng()) return false;
    wr32(FLCN_HWCFG_ID, rd32(NV_PMC_BOOT_0));
    return true;
}

void PascalGPU::pmuCode(uint32_t pmu, uint32_t img, uint32_t len, bool sec) {
    wr32(FLCN_IMEMC, 0x01000000 | (sec ? 0x10000000 : 0) | pmu);
    uint32_t i;
    for (i = 0; i < len; i += 4) {
        if ((i & 0xff) == 0) wr32(FLCN_IMEMT, (pmu + i) >> 8);
        wr32(FLCN_IMEMD, rom32(img + i));
    }
    while (i & 0xff) { wr32(FLCN_IMEMD, 0); i += 4; }
}

void PascalGPU::pmuData(uint32_t pmu, uint32_t img, uint32_t len) {
    wr32(FLCN_DMEMC, 0x01000000 | pmu);
    for (uint32_t i = 0; i < len; i += 4) wr32(FLCN_DMEMD, rom32(img + i));
}

uint32_t PascalGPU::pmuArgs(uint32_t argp, uint32_t argi) {
    wr32(FLCN_DMEMC, argp);
    wr32(FLCN_DMEMC, rd32(FLCN_DMEMD) + argi);
    return rd32(FLCN_DMEMD);
}

void PascalGPU::pmuExec(uint32_t init_addr) {
    wr32(FLCN_BOOTVEC, init_addr);
    wr32(FLCN_DMACTL, 0);
    wr32(FLCN_CPUCTL, 0x2);
}

bool PascalGPU::loadApp(const PmuApp &a) {
    if (!resetPmu()) return false;
    pmuCode(a.boot_addr_pmu, a.boot_addr, a.boot_size, false);
    pmuCode(a.code_addr_pmu, a.code_addr, a.code_size, true);
    pmuData(a.data_addr_pmu, a.data_addr, a.data_size);
    return true;
}

// gm200_devinit_post
bool PascalGPU::runDevinit() {
    uint8_t ver; uint16_t size, I;
    if (!findBitToken('I', &ver, &size, &I) || ver != 1 || size < 0x1c) {
        PSLOG("token BIT 'I' assente o non valido"); setProperty("PS-result", "BIT I non valido"); return false;
    }
    PmuApp app;
    if (!findPmuApp(kAppDevinit, &app)) { setProperty("PS-result", "app DEVINIT non trovata"); return false; }
    if (!loadApp(app)) { setProperty("PS-result", "reset PMU fallito"); return false; }

    uint32_t t1 = rom16(I + 0x14), l1 = rom16(I + 0x16), t2 = rom16(I + 0x18), l2 = rom16(I + 0x1a);
    uint32_t d1 = pmuArgs(app.args_addr_pmu + 0x08, 0x08);
    pmuData(d1, t1, l1);
    uint32_t d2 = pmuArgs(app.args_addr_pmu + 0x08, 0x10);
    pmuData(d2, t2, l2);
    PSLOG("tabelle init: 0x%x (%u B) -> DMEM 0x%x, 0x%x (%u B) -> DMEM 0x%x", t1, l1, d1, t2, l2, d2);
    put32("PS-init-table1-dmem", d1); put32("PS-init-table2-dmem", d2);

    wr32(FLCN_MAILBOX, 0x5000);
    pmuExec(app.init_addr_pmu);
    uint64_t t0 = 0, now = 0;
    clock_get_uptime(&t0);
    bool done = false;
    uint32_t mb = 0;
    for (int ms = 0; ms < 2000; ms++) {
        mb = rd32(FLCN_MAILBOX);
        if (mb & 0x2000) { done = true; break; }
        IOSleep(1);
    }
    clock_get_uptime(&now);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now - t0, &ns);
    PSLOG("DEVINIT %s dopo %llu ms (mailbox 0x%08x, cpuctl 0x%08x)", done ? "FINITO" : "TIMEOUT",
          (unsigned long long)(ns / 1000000), mb, rd32(FLCN_CPUCTL));
    put32("PS-devinit-ms", (uint32_t)(ns / 1000000)); put32("PS-mailbox", mb); put32("PS-cpuctl", rd32(FLCN_CPUCTL));
    setProperty("PS-result", done ? "devinit finito" : "devinit timeout");
    return done;
}

// gm200_devinit_preos: esegue PRE_OS senza aspettare il risultato
void PascalGPU::runPreOs() {
    PmuApp app;
    if (!findPmuApp(kAppPreOs, &app)) { setProperty("PS-preos", "non trovata"); return; }
    if (!loadApp(app)) { setProperty("PS-preos", "reset PMU fallito"); return; }
    pmuExec(app.init_addr_pmu);
    setProperty("PS-preos", "avviata");
    PSLOG("PRE_OS avviata");
}

void PascalGPU::report(const char *prefix) {
    char key[40];
    uint32_t devinit = rd32(NV_DEVINIT_STATUS), memrng = rd32(NV_PFB_MMU_LOCAL_MEMORY_RANGE);
    uint32_t enable = rd32(NV_PMC_ENABLE), fbpa = rd32(NV_TOP_FBPA_COUNT), totalMB = 0;
    snprintf(key, sizeof key, "PS-%s-devinit", prefix); put32(key, devinit);
    snprintf(key, sizeof key, "PS-%s-mem-range", prefix); put32(key, memrng);
    snprintf(key, sizeof key, "PS-%s-pmc-enable", prefix); put32(key, enable);
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t mb = rd32(NV_PFBPA_AMOUNT + i * NV_PFBPA_STRIDE);
        snprintf(key, sizeof key, "PS-%s-fbpa%u-amount", prefix, i); put32(key, mb);
        if (i < fbpa && mb && (mb >> 16) != 0xbadf && mb <= 16384) totalMB += mb;
    }
    snprintf(key, sizeof key, "PS-%s-vram-mb", prefix); put32(key, totalMB);
    PSLOG("[%s] DEVINIT 0x%08x MEM_RANGE 0x%08x PMC_ENABLE 0x%08x VRAM %u MB", prefix, devinit, memrng, enable, totalMB);
}

static constexpr uint32_t kSampleWords = 16;   // 64 byte per campione

static uint32_t fnv1a(const uint32_t *w, uint32_t n) {
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t byte = 0; byte < sizeof(uint32_t); byte++) {
            hash ^= (w[i] >> (byte * 8)) & 0xFF;
            hash *= 16777619u;
        }
    return hash;
}

// solo letture: come sono legate le BAR e se c'è una regione VPR bloccata
void PascalGPU::reportBarBinds() {
    uint32_t win = rd32(NV_PBUS_BAR0_WINDOW), bar1 = rd32(NV_PBUS_BAR1_BLOCK);
    uint32_t bind = rd32(NV_PBUS_BIND_STATUS), bar2 = rd32(NV_PBUS_BAR2_BLOCK), vpr = rd32(NV_PFB_VPR_STATUS);
    put32("PS-bar0-window", win); put32("PS-bar1-block", bar1); put32("PS-bind-status", bind);
    put32("PS-bar2-block", bar2); put32("PS-vpr-status", vpr);
    setProperty("PS-bar1-mode", (bar1 & 0x80000000u) ? "virtuale" : "fisico");
    PSLOG("BAR0_WINDOW 0x%08x BAR1_BLOCK 0x%08x (%s) BIND_STATUS 0x%08x BAR2_BLOCK 0x%08x VPR 0x%08x",
          win, bar1, (bar1 & 0x80000000u) ? "virtuale" : "fisico", bind, bar2, vpr);
}

// 64 byte da BAR1[offset] e dallo stesso indirizzo fisico via PRAMIN; il chiamante gestisce 0x1700
void PascalGPU::compareSample(uint32_t index, uint32_t offset, volatile const uint8_t *bar1) {
    uint32_t a[kSampleWords], b[kSampleWords];
    volatile const uint32_t *p = (volatile const uint32_t *)(bar1 + offset);
    for (uint32_t i = 0; i < kSampleWords; i++) a[i] = p[i];

    wr32(NV_PBUS_BAR0_WINDOW, (offset & ~(kPraminSize - 1)) >> 16);   // TARGET 0 = VRAM
    (void)rd32(NV_PBUS_BAR0_WINDOW);                                    // la scrittura arriva prima delle letture
    uint32_t in = offset & (kPraminSize - 1);
    for (uint32_t i = 0; i < kSampleWords; i++) b[i] = rd32(NV_PRAMIN + in + i * 4);

    bool match = true;
    for (uint32_t i = 0; i < kSampleWords; i++) if (a[i] != b[i]) match = false;
    uint32_t ha = fnv1a(a, kSampleWords), hb = fnv1a(b, kSampleWords);

    char key[48];
    snprintf(key, sizeof key, "PS-cmp-%u-offset", index); put32(key, offset);
    snprintf(key, sizeof key, "PS-cmp-%u-bar1-hash", index); put32(key, ha);
    snprintf(key, sizeof key, "PS-cmp-%u-pramin-hash", index); put32(key, hb);
    snprintf(key, sizeof key, "PS-cmp-%u-bar1-word0", index); put32(key, a[0]);
    snprintf(key, sizeof key, "PS-cmp-%u-pramin-word0", index); put32(key, b[0]);
    snprintf(key, sizeof key, "PS-cmp-%u-match", index); setProperty(key, match ? "Yes" : "No");
    PSLOG("confronto %u offset 0x%08x: BAR1 0x%08x PRAMIN 0x%08x -> %s",
          index, offset, ha, hb, match ? "UGUALI" : "diversi");
}

// hash FNV-1a di una pagina letta da BAR1, senza buffer
static uint32_t pageHash(volatile const uint32_t *p) {
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < kWrWords; i++) {
        uint32_t w = p[i];
        for (uint32_t byte = 0; byte < 4; byte++) { hash ^= (w >> (byte * 8)) & 0xFF; hash *= 16777619u; }
    }
    return hash;
}

static uint32_t patternA(uint32_t i) { return 0xA5000000u | (i * 4); }   // dipende dall'indirizzo

// ANALISI_06 §4-§6. Il chiamante rimette a posto la finestra 0x1700 dopo.
void PascalGPU::writeTest(volatile uint8_t *bar1, bool cmpOk) {
    if (!testEnabled("-ppostwr")) { if (!fCmdFlag) setProperty("PS-wr-enabled", "No"); return; }
    setProperty("PS-wr-enabled", "Yes");
    put32("PS-wr-target", kWrTarget);

    // §4 controlli preliminari
    uint32_t memrng = rd32(NV_PFB_MMU_LOCAL_MEMORY_RANGE);
    uint64_t vram = (uint64_t)((memrng >> 4) & 0x3f) << ((memrng & 0xf) + 20);
    const char *fail = nullptr;
    if (!(rd32(NV_DEVINIT_STATUS) & 0x2)) fail = "POST non fatto";
    else if ((vram != (2ULL << 30) && vram != (3ULL << 30) && vram != (4ULL << 30)) || (memrng & 0x40000000u)) fail = "VRAM non supportata (attesi 2, 3 o 4 GiB)";
    else if (rd32(NV_PBUS_BAR1_BLOCK) & 0x80000000u) fail = "BAR1 non in modo fisico";
    else if (rd32(NV_PBUS_BIND_STATUS) != 0) fail = "bind BAR in corso";
    else if (!cmpOk) fail = "confronto BAR1/PRAMIN non 6/6";
    if (fail) { setProperty("PS-wr-precheck", fail); setProperty("PS-wr-result", "non eseguito"); PSLOG("scrittura: %s", fail); return; }

    uint32_t *saved = (uint32_t *)IOMalloc(kWrPage), *check = (uint32_t *)IOMalloc(kWrPage);
    if (!saved || !check) {
        if (saved) IOFree(saved, kWrPage);
        if (check) IOFree(check, kWrPage);
        setProperty("PS-wr-precheck", "memoria"); setProperty("PS-wr-result", "non eseguito");
        return;
    }
    volatile uint32_t *page = (volatile uint32_t *)(bar1 + kWrTarget);
    volatile const uint32_t *before = (volatile const uint32_t *)(bar1 + kWrTarget - kWrPage);
    volatile const uint32_t *after  = (volatile const uint32_t *)(bar1 + kWrTarget + kWrPage);

    // la pagina deve essere stabile e uguale nei due canali; si salvano gli hash dei vicini
    for (uint32_t i = 0; i < kWrWords; i++) saved[i] = page[i];
    for (uint32_t i = 0; i < kWrWords; i++) check[i] = page[i];
    praminWindow(kWrTarget);
    bool stable = true, sameChannels = true;
    for (uint32_t i = 0; i < kWrWords; i++) {
        if (saved[i] != check[i]) stable = false;
        if (saved[i] != praminRd(kWrTarget + i * 4)) sameChannels = false;
    }
    uint32_t hBefore0 = pageHash(before), hAfter0 = pageHash(after);
    if (!stable || !sameChannels) {
        setProperty("PS-wr-precheck", !stable ? "pagina instabile" : "pagina diversa tra BAR1 e PRAMIN");
        setProperty("PS-wr-result", "non eseguito");
        IOFree(saved, kWrPage); IOFree(check, kWrPage);
        return;
    }
    setProperty("PS-wr-precheck", "ok");

    uint32_t firstError = kNoError;
    auto note = [&firstError](uint32_t i) { if (firstError == kNoError) firstError = i * 4; };

    // §5.2-3 motivo A via BAR1, riletto da BAR1 e PRAMIN
    for (uint32_t i = 0; i < kWrWords; i++) page[i] = patternA(i);
    OSSynchronizeIO();
    (void)page[kWrWords - 1];                 // le scritture PCIe sono "posted": la lettura le fa arrivare
    uint32_t aBar1 = 0, aPramin = 0;
    for (uint32_t i = 0; i < kWrWords; i++) if (page[i] != patternA(i)) { aBar1++; note(i); }
    for (uint32_t i = 0; i < kWrWords; i++) if (praminRd(kWrTarget + i * 4) != patternA(i)) { aPramin++; note(i); }

    // §5.4-5 motivo ~A via PRAMIN, riletto da PRAMIN e BAR1
    for (uint32_t i = 0; i < kWrWords; i++) praminWr(kWrTarget + i * 4, ~patternA(i));
    OSSynchronizeIO();
    (void)praminRd(kWrTarget + kWrPage - 4);
    uint32_t bPramin = 0, bBar1 = 0;
    for (uint32_t i = 0; i < kWrWords; i++) if (praminRd(kWrTarget + i * 4) != ~patternA(i)) { bPramin++; note(i); }
    for (uint32_t i = 0; i < kWrWords; i++) if (page[i] != ~patternA(i)) { bBar1++; note(i); }

    // §5.6-7 ripristino dell'originale via BAR1, verificato nei due canali
    for (uint32_t i = 0; i < kWrWords; i++) page[i] = saved[i];
    OSSynchronizeIO();
    (void)page[kWrWords - 1];
    bool restoreOk = true;
    for (uint32_t i = 0; i < kWrWords; i++)
        if (page[i] != saved[i] || praminRd(kWrTarget + i * 4) != saved[i]) restoreOk = false;

    // §5.8 i vicini non devono essere cambiati
    bool neighborsOk = pageHash(before) == hBefore0 && pageHash(after) == hAfter0;

    put32("PS-wr-a-bar1-errors", aBar1); put32("PS-wr-a-pramin-errors", aPramin);
    put32("PS-wr-b-pramin-errors", bPramin); put32("PS-wr-b-bar1-errors", bBar1);
    put32("PS-wr-first-error-offset", firstError);
    setProperty("PS-wr-restore-ok", restoreOk ? "Yes" : "No");
    setProperty("PS-wr-neighbors-ok", neighborsOk ? "Yes" : "No");
    bool ok = !aBar1 && !aPramin && !bPramin && !bBar1 && restoreOk && neighborsOk;
    setProperty("PS-wr-result", ok ? "scrittura e ripristino ok" : "errori");
    PSLOG("scrittura 0x%08x: A bar1 %u pramin %u, ~A pramin %u bar1 %u, ripristino %s, vicini %s -> %s",
          kWrTarget, aBar1, aPramin, bPramin, bBar1, restoreOk ? "ok" : "NO", neighborsOk ? "ok" : "NO",
          ok ? "OK" : "ERRORI");
    IOFree(saved, kWrPage); IOFree(check, kWrPage);
}

// Solo letture (ANALISI_07 §6). I registri sono pubblicati in un ordine fisso: la tabella kFifoRegs qui
// sotto è anche la chiave per decodificare "PS-fifo-regs" (una parola a 32 bit per registro).
static const uint32_t kFifoRegs[] = {
    0x000200, 0x000204,                                         // PMC_ENABLE, enable PBDMA
    0x002004, 0x002254, 0x002270, 0x002274,                     // PBDMA presenti?, USERD BAR1, runlist base/submit
    0x002280, 0x002284, 0x002288, 0x00228c, 0x002290, 0x002294, // stato delle runlist 0-2 (base, info)
    0x002298, 0x00229c, 0x0022a0, 0x0022a4, 0x0022a8, 0x0022ac, // runlist 3-5
    0x002390, 0x002394, 0x002398, 0x00239c,                     // PBDMA -> runlist
    0x002100, 0x002140, 0x002a04, 0x002630, 0x002634,           // intr, intr_en, ?, block runlist, preempt
    0x800000, 0x800004, 0x800008, 0x80000c, 0x800010, 0x800014, 0x800018, 0x80001c,  // PCCSR canali 0-3
    0x800020, 0x800024, 0x800028, 0x80002c, 0x800030, 0x800034, 0x800038, 0x80003c,  // PCCSR canali 4-7
};

void PascalGPU::reportFifo() {
    static constexpr uint32_t kPtop = 0x022700, kPtopWords = 64;
    uint32_t ptop[kPtopWords];
    uint32_t used = 0;
    for (uint32_t i = 0; i < kPtopWords; i++) { ptop[i] = rd32(kPtop + i * 4); if (ptop[i]) used++; }
    OSData *d = OSData::withBytes(ptop, sizeof ptop);
    if (d) { setProperty("PS-ptop", d); d->release(); }
    put32("PS-ptop-nonzero", used);

    constexpr uint32_t n = sizeof(kFifoRegs) / sizeof(kFifoRegs[0]);
    uint32_t vals[n];
    for (uint32_t i = 0; i < n; i++) vals[i] = rd32(kFifoRegs[i]);
    OSData *f = OSData::withBytes(vals, sizeof vals);
    if (f) { setProperty("PS-fifo-regs", f); f->release(); }
    put32("PS-fifo-regs-count", n);
    PSLOG("PTOP: %u voci non nulle; FIFO: %u registri letti (PMC_ENABLE 0x%08x, 0x204 0x%08x)",
          used, n, vals[0], vals[1]);
}

// attende che (reg & mask) sia diverso da zero (wantSet) o zero (!wantSet), con passo di 10 us
bool PascalGPU::waitReg(uint32_t reg, uint32_t mask, bool wantSet, uint32_t timeoutUs) {
    for (uint32_t t = 0; t <= timeoutUs; t += 10) {
        bool set = (rd32(reg) & mask) != 0;
        if (set == wantSet) return true;
        IODelay(10);
    }
    return false;
}

// ANALISI_08 §3-§5. Il chiamante rimette a posto la finestra 0x1700 dopo.
void PascalGPU::cmdTest(volatile uint8_t *bar1, bool cmpOk) {
    if (!testEnabled("-ppostcmd")) { if (!fCmdFlag) setProperty("PS-cmd-enabled", "No"); return; }
    setProperty("PS-cmd-enabled", "Yes");
    volatile uint32_t *m = (volatile uint32_t *)bar1;      // BAR1 in modo fisico: offset = indirizzo VRAM
    auto W = [m](uint32_t a, uint32_t v) { m[a / 4] = v; };
    auto R = [m](uint32_t a) -> uint32_t { return m[a / 4]; };

    // §4.1 controlli preliminari: se uno fallisce non si scrive niente
    uint32_t memrng = rd32(NV_PFB_MMU_LOCAL_MEMORY_RANGE);
    uint64_t vram = (uint64_t)((memrng >> 4) & 0x3f) << ((memrng & 0xf) + 20);
    const char *fail = nullptr;
    if (!(rd32(NV_DEVINIT_STATUS) & 0x2)) fail = "POST non fatto";
    else if ((vram != (2ULL << 30) && vram != (3ULL << 30) && vram != (4ULL << 30))) fail = "VRAM non supportata (attesi 2, 3 o 4 GiB)";
    else if (rd32(NV_PBUS_BAR1_BLOCK) & 0x80000000u) fail = "BAR1 non in modo fisico";
    else if (!cmpOk) fail = "confronto BAR1/PRAMIN non 6/6";
    else if (rd32(NV_PCCSR_INST + kCmdChid * 8) || rd32(NV_PCCSR_CTRL + kCmdChid * 8)) fail = "canale 0 già in uso";
    else if (rd32(NV_PFIFO_RL_BASE) != 0) fail = "runlist già caricata";
    else if (!((rd32(NV_PFIFO_RUNQ_MAP + kCmdPbdma * 4) >> kCmdRunl) & 1)) fail = "PBDMA 2 non serve la runlist 5";
    else if (rd32(NV_PFIFO_RUNQ_STAT + kCmdPbdma * 4) & 0xe000) fail = "PBDMA 2 occupata";
    else if (rd32(NV_PFIFO_RL_INFO + kCmdRunl * 8) & 0x00100000) fail = "aggiornamento runlist in corso";
    else if (rd32(NV_PFIFO_USERD_BAR1) != 0) fail = "USERD BAR1 già impostato";
    else if (rd32(NV_PFIFO_RL_BLOCK) & (1u << kCmdRunl)) fail = "runlist 5 bloccata";
    if (fail) { setProperty("PS-cmd-precheck", fail); setProperty("PS-cmd-result", "non eseguito"); PSLOG("comando: %s", fail); return; }

    uint32_t *saved = (uint32_t *)IOMalloc(kCmdSize);
    if (!saved) { setProperty("PS-cmd-precheck", "memoria"); setProperty("PS-cmd-result", "non eseguito"); return; }
    setProperty("PS-cmd-precheck", "ok");
    for (uint32_t i = 0; i < kCmdSize / 4; i++) saved[i] = R(kCmdBase + i * 4);

    // §3 strutture in VRAM, scritte via BAR1
    for (uint32_t a = kCmdBase; a < kCmdBase + kCmdSize; a += 4) W(a, 0);
    W(kCmdPd3, gp100Pde(kCmdPd2));
    W(kCmdPd2, gp100Pde(kCmdPd1));
    W(kCmdPd1, gp100Pde(kCmdPd0));
    W(kCmdPd0 + ((kCmdBase >> 21) & 0xff) * 16 + 8, gp100Pde(kCmdPt));   // byte 8-15: tabella da 4 KiB
    for (uint32_t i = 0; i < kCmdPages; i++) W(kCmdPt + ((kCmdBase >> 12) & 0x1ff) * 8 + i * 8, gp100Pte(kCmdBase + i * 0x1000));
    W(kCmdInst + 0x200, kCmdPd3 | (1u << 10) | (1u << 11));   // VER2, pagine grandi da 64 KiB, VRAM
    W(kCmdInst + 0x208, 0xffffffffu);
    W(kCmdInst + 0x20c, 0x0001ffffu);
    static const struct { uint32_t off, val; } ramfc[] = {     // gk104_chan_ramfc_write
        { 0x08, kCmdUserd }, { 0x0c, 0 }, { 0x10, 0x0000face }, { 0x30, 0xfffff902 },
        { 0x48, kCmdGpfifo }, { 0x4c, 9u << 16 }, { 0x84, 0x20400000 }, { 0x94, 0x30000fff },
        { 0x9c, 0x00000100 }, { 0xac, 0x0000001f }, { 0xb8, 0xf8000000 }, { 0xe4, 0 },
        { 0xe8, kCmdChid }, { 0xf8, 0x10003080 }, { 0xfc, 0x10000010 },
    };
    for (const auto &r : ramfc) W(kCmdInst + r.off, r.val);
    // pushbuffer: SEMAPHOREA..D (clc06f.h), RELEASE a 4 byte
    W(kCmdPb + 0x00, 0x20000000u | (4u << 16) | (0x10 >> 2));
    W(kCmdPb + 0x04, 0);
    W(kCmdPb + 0x08, kCmdSem);
    W(kCmdPb + 0x0c, kCmdPayload);
    W(kCmdPb + 0x10, 0x2u | (1u << 24));
    W(kCmdGpfifo + 0x0, kCmdPb);
    W(kCmdGpfifo + 0x4, 5u << 10);
    // runlist: intestazione TSG (gk110_runl_insert_cgrp) e canale (gp100_runl_insert_chan, runq 0)
    W(kCmdRl + 0x0, (1u << 26) | (128u << 18) | (3u << 14) | 0x2000u | kCmdTsg);
    W(kCmdRl + 0x4, 0);
    W(kCmdRl + 0x8, kCmdChid);
    W(kCmdRl + 0xc, kCmdInst >> 12);
    OSSynchronizeIO();
    (void)R(kCmdRl + 0xc);

    // le strutture devono essere identiche viste da PRAMIN (stessa finestra da 1 MiB)
    praminWindow(kCmdBase);
    bool tablesOk = true;
    for (uint32_t a = kCmdBase; a < kCmdBase + kCmdSize; a += 4) if (praminRd(a) != R(a)) { tablesOk = false; break; }
    setProperty("PS-cmd-tables-ok", tablesOk ? "Yes" : "No");

    bool runlistOk = false, kicked = false, done = false, tlbOk = false;
    uint32_t gpGet = 0, sem = 0, waitedUs = 0;
    uint32_t savedUserd = rd32(NV_PFIFO_USERD_BAR1);
    uint32_t savedPmc = rd32(NV_PMC_ENABLE);
    put32("PS-cmd-pmc-before", savedPmc);
    if (tablesOk) {
        // accende LCE2 (nvkm_mc_enable: bit di PMC_ENABLE dall'indice di reset PTOP) e rilegge
        mask32(NV_PMC_ENABLE, kCmdEngnPmc, kCmdEngnPmc);
        put32("PS-cmd-pmc-after", rd32(NV_PMC_ENABLE));
        IODelay(20);
        // §4.3 invalidazione TLB (gp100_vmm_invalidate_pdb + gf100_vmm_invalidate)
        tlbOk = waitReg(NV_MMU_CTRL, 0x00ff0000, true, 2000);     // "free flush slots" diverso da zero
        wr32(NV_MMU_INV_PDB, (kCmdPd3 >> 12) << 4);
        wr32(NV_MMU_INV_PDB_HI, 0);
        wr32(NV_MMU_INV_TRIGGER, 0x80000001);
        tlbOk = waitReg(NV_MMU_CTRL, 0x00008000, true, 2000) && tlbOk;
        // §4.4-6 USERD, PBDMA 2 (interrupt lasciati spenti), bind e start del canale
        wr32(NV_PFIFO_USERD_BAR1, 0x10000000u | (kCmdUserd >> 12));
        mask32(NV_PPBDMA_13C + kCmdPbdma * 0x2000, 0x10000100, 0);
        wr32(NV_PPBDMA_INTR + kCmdPbdma * 0x2000, 0xffffffff);
        wr32(NV_PCCSR_INST + kCmdChid * 8, 0x80000000u | (kCmdInst >> 12));
        mask32(NV_PCCSR_CTRL + kCmdChid * 8, 0x400, 0x400);
        // §4.7 runlist
        wr32(NV_PFIFO_RL_BASE, kCmdRl >> 12);
        wr32(NV_PFIFO_RL_SUBMIT, (kCmdRunl << 20) | 2);
        runlistOk = waitReg(NV_PFIFO_RL_INFO + kCmdRunl * 8, 0x00100000, false, 100000);
        // §4.8-9 kick: GP_PUT = 1 nella USERD via BAR1, poi attesa di GP_GET e del semaphore
        if (runlistOk) {
            W(kCmdUserd + 0x8c, 1);
            OSSynchronizeIO();
            (void)R(kCmdUserd + 0x8c);
            kicked = true;
            for (waitedUs = 0; waitedUs <= 100000; waitedUs += 10) {
                gpGet = R(kCmdUserd + 0x88);
                sem = R(kCmdSem);
                if (gpGet == 1 && sem == kCmdPayload) { done = true; break; }
                IODelay(10);
            }
        }
    }

    // diagnosi, letta prima dello smontaggio
    put32("PS-cmd-pfifo-intr", rd32(NV_PFIFO_INTR));
    put32("PS-cmd-pbdma-intr", rd32(NV_PPBDMA_INTR + kCmdPbdma * 0x2000));
    put32("PS-cmd-engine-status", rd32(NV_PFIFO_ENGN_STAT + kCmdEngn * 8));
    put32("PS-cmd-runlist-info", rd32(NV_PFIFO_RL_INFO + kCmdRunl * 8));
    put32("PS-cmd-pbdma-status", rd32(NV_PFIFO_RUNQ_STAT + kCmdPbdma * 4));
    put32("PS-cmd-pccsr-ctrl", rd32(NV_PCCSR_CTRL + kCmdChid * 8));
    put32("PS-cmd-mmu-ctrl", rd32(NV_MMU_CTRL));
    put32("PS-cmd-runlist-block", rd32(NV_PFIFO_RL_BLOCK));
    put32("PS-cmd-gp-get", gpGet);
    put32("PS-cmd-semaphore", sem);
    put32("PS-cmd-waited-us", waitedUs);
    setProperty("PS-cmd-tlb-ok", tlbOk ? "Yes" : "No");
    setProperty("PS-cmd-runlist-ok", runlistOk ? "Yes" : "No");
    setProperty("PS-cmd-kicked", kicked ? "Yes" : "No");

    // §4.10 smontaggio, comunque sia andata
    bool teardownOk = true;
    if (tablesOk) {
        mask32(NV_PCCSR_CTRL + kCmdChid * 8, 0x800, 0x800);
        wr32(NV_PFIFO_PREEMPT, 0x01000000u | kCmdTsg);
        teardownOk = waitReg(NV_PFIFO_PREEMPT, 0x00100000, false, 100000) && teardownOk;
        wr32(NV_PFIFO_RL_SUBMIT, (kCmdRunl << 20) | 0);
        teardownOk = waitReg(NV_PFIFO_RL_INFO + kCmdRunl * 8, 0x00100000, false, 100000) && teardownOk;
        wr32(NV_PCCSR_INST + kCmdChid * 8, 0);
        wr32(NV_PFIFO_RL_BASE, 0);
        wr32(NV_PFIFO_USERD_BAR1, savedUserd);
        wr32(NV_PPBDMA_INTR + kCmdPbdma * 0x2000, 0xffffffff);   // pulisce eventuali interrupt pendenti
        teardownOk = teardownOk && rd32(NV_PCCSR_INST + kCmdChid * 8) == 0;
        // LCE2 torna com'era (spento se lo era prima del test)
        mask32(NV_PMC_ENABLE, kCmdEngnPmc, savedPmc & kCmdEngnPmc);
        put32("PS-cmd-pmc-restored", rd32(NV_PMC_ENABLE));
        teardownOk = teardownOk && rd32(NV_PMC_ENABLE) == savedPmc;
    }
    for (uint32_t i = 0; i < kCmdSize / 4; i++) W(kCmdBase + i * 4, saved[i]);
    OSSynchronizeIO();
    bool restoreOk = true;
    for (uint32_t i = 0; i < kCmdSize / 4; i++) if (R(kCmdBase + i * 4) != saved[i]) { restoreOk = false; break; }
    IOFree(saved, kCmdSize);

    setProperty("PS-cmd-teardown-ok", teardownOk ? "Yes" : "No");
    setProperty("PS-cmd-restore-ok", restoreOk ? "Yes" : "No");
    const char *result = done ? "comando eseguito" :
                         !tablesOk ? "strutture non coerenti" :
                         !runlistOk ? "runlist non accettata" :
                         gpGet == 0 ? "GP_GET fermo (kick non visto?)" : "GP_GET avanzato ma semaphore assente";
    setProperty("PS-cmd-result", result);
    PSLOG("comando: %s (GP_GET %u, semaphore 0x%08x, %u us; smontaggio %s, ripristino %s)",
          result, gpGet, sem, waitedUs, teardownOk ? "ok" : "NO", restoreOk ? "ok" : "NO");
}

void PascalGPU::engnStatus(const char *key) {
    char buf[kEngnCount * 11 + 1];
    uint32_t pos = 0;
    for (uint32_t n = 0; n < kEngnCount && pos < sizeof buf; n++)
        pos += (uint32_t)snprintf(buf + pos, sizeof buf - pos, "%s%08x", n ? " " : "", rd32(NV_PFIFO_ENGN_STAT + n * 8));
    setProperty(key, buf);
}

// ANALISI_09 §2-§5: copia di una pagina di VRAM con il copy engine LCE2. Il canale è quello del Test 13
// (cmdTest), qui ricostruito per intero: cmdTest resta invariato. Il chiamante rimette a posto 0x1700.
void PascalGPU::ceTest(volatile uint8_t *bar1, bool cmpOk) {
    if (!testEnabled("-ppostce")) { if (!fCmdFlag) setProperty("PS-ce-enabled", "No"); return; }
    setProperty("PS-ce-enabled", "Yes");
    volatile uint32_t *m = (volatile uint32_t *)bar1;      // BAR1 in modo fisico: offset = indirizzo VRAM
    auto W = [m](uint32_t a, uint32_t v) { m[a / 4] = v; };
    auto R = [m](uint32_t a) -> uint32_t { return m[a / 4]; };

    // §4.1 controlli preliminari: se uno fallisce non si scrive niente
    uint32_t memrng = rd32(NV_PFB_MMU_LOCAL_MEMORY_RANGE);
    uint64_t vram = (uint64_t)((memrng >> 4) & 0x3f) << ((memrng & 0xf) + 20);
    const char *fail = nullptr;
    if (!(rd32(NV_DEVINIT_STATUS) & 0x2)) fail = "POST non fatto";
    else if ((vram != (2ULL << 30) && vram != (3ULL << 30) && vram != (4ULL << 30))) fail = "VRAM non supportata (attesi 2, 3 o 4 GiB)";
    else if (rd32(NV_PBUS_BAR1_BLOCK) & 0x80000000u) fail = "BAR1 non in modo fisico";
    else if (!cmpOk) fail = "confronto BAR1/PRAMIN non 6/6";
    else if (rd32(NV_PCCSR_INST + kCmdChid * 8) || rd32(NV_PCCSR_CTRL + kCmdChid * 8)) fail = "canale 0 già in uso";
    else if (rd32(NV_PFIFO_RL_BASE) != 0) fail = "runlist già caricata";
    else if (!((rd32(NV_PFIFO_RUNQ_MAP + kCmdPbdma * 4) >> kCmdRunl) & 1)) fail = "PBDMA 2 non serve la runlist 5";
    else if (rd32(NV_PFIFO_RUNQ_STAT + kCmdPbdma * 4) & 0xe000) fail = "PBDMA 2 occupata";
    else if (rd32(NV_PFIFO_RL_INFO + kCmdRunl * 8) & 0x00100000) fail = "aggiornamento runlist in corso";
    else if (rd32(NV_PFIFO_USERD_BAR1) != 0) fail = "USERD BAR1 già impostato";
    else if (rd32(NV_PFIFO_RL_BLOCK) & (1u << kCmdRunl)) fail = "runlist 5 bloccata";
    else if (rd32(NV_PFIFO_INTR) != 0) fail = "interrupt PFIFO pendenti";
    else if (rd32(NV_PFIFO_MMU_FAULT_ID) != 0) fail = "fault MMU pendente";
    else if (rd32(NV_PMC_ENABLE) & kCmdEngnPmc) fail = "LCE2 già acceso";
    if (fail) { setProperty("PS-ce-precheck", fail); setProperty("PS-ce-result", "non eseguito"); PSLOG("copia CE: %s", fail); return; }

    uint32_t *saved = (uint32_t *)IOMalloc(kCeSize);
    if (!saved) { setProperty("PS-ce-precheck", "memoria"); setProperty("PS-ce-result", "non eseguito"); return; }
    setProperty("PS-ce-precheck", "ok");
    for (uint32_t i = 0; i < kCeSize / 4; i++) saved[i] = R(kCmdBase + i * 4);

    // §2 strutture in VRAM, scritte via BAR1 (come cmdTest, ma 13 pagine mappate)
    for (uint32_t a = kCmdBase; a < kCmdBase + kCeSize; a += 4) W(a, 0);
    W(kCmdPd3, gp100Pde(kCmdPd2));
    W(kCmdPd2, gp100Pde(kCmdPd1));
    W(kCmdPd1, gp100Pde(kCmdPd0));
    W(kCmdPd0 + ((kCmdBase >> 21) & 0xff) * 16 + 8, gp100Pde(kCmdPt));   // byte 8-15: tabella da 4 KiB
    for (uint32_t i = 0; i < kCePages; i++) W(kCmdPt + ((kCmdBase >> 12) & 0x1ff) * 8 + i * 8, gp100Pte(kCmdBase + i * 0x1000));
    W(kCmdInst + 0x200, kCmdPd3 | (1u << 10) | (1u << 11));   // VER2, pagine grandi da 64 KiB, VRAM
    W(kCmdInst + 0x208, 0xffffffffu);
    W(kCmdInst + 0x20c, 0x0001ffffu);
    static const struct { uint32_t off, val; } ramfc[] = {     // gk104_chan_ramfc_write
        { 0x08, kCmdUserd }, { 0x0c, 0 }, { 0x10, 0x0000face }, { 0x30, 0xfffff902 },
        { 0x48, kCmdGpfifo }, { 0x4c, 9u << 16 }, { 0x84, 0x20400000 }, { 0x94, 0x30000fff },
        { 0x9c, 0x00000100 }, { 0xac, 0x0000001f }, { 0xb8, 0xf8000000 }, { 0xe4, 0 },
        { 0xe8, kCmdChid }, { 0xf8, 0x10003080 }, { 0xfc, 0x10000010 },
    };
    for (const auto &r : ramfc) W(kCmdInst + r.off, r.val);
    // §3 pushbuffer, 22 parole
    const uint32_t pb[] = {
        pbHdr(0, 0x010, 4), 0, kCeSemHost, kCmdPayload, 0x2u | (1u << 24),   // host: SEMAPHOREA..D, release 4 byte
        pbHdr(kCeSubc, 0x000, 1), kCeClass,                                  // SET_OBJECT
        pbHdr(kCeSubc, 0x240, 3), 0, kCeSemCe, kCePayload,                   // SET_SEMAPHORE_A/B/PAYLOAD
        pbHdr(kCeSubc, 0x400, 8), 0, kCeSrc, 0, kCeDst,                      // OFFSET_IN/OUT alto, basso
            0x1000, 0x1000, 0x1000, 1,                                       // PITCH_IN/OUT, LINE_LENGTH_IN, LINE_COUNT
        pbHdr(kCeSubc, 0x300, 1), kCeLaunch,                                 // LAUNCH_DMA
    };
    constexpr uint32_t pbWords = sizeof pb / sizeof pb[0];
    static_assert(pbWords == 22, "pushbuffer di 22 parole");
    for (uint32_t i = 0; i < pbWords; i++) W(kCmdPb + i * 4, pb[i]);
    W(kCmdGpfifo + 0x0, kCmdPb);
    W(kCmdGpfifo + 0x4, pbWords << 10);
    // runlist: intestazione TSG e canale, come cmdTest
    W(kCmdRl + 0x0, (1u << 26) | (128u << 18) | (3u << 14) | 0x2000u | kCmdTsg);
    W(kCmdRl + 0x4, 0);
    W(kCmdRl + 0x8, kCmdChid);
    W(kCmdRl + 0xc, kCmdInst >> 12);
    // sorgente con contenuto noto, destinazione con un valore diverso
    for (uint32_t i = 0; i < kCeWords; i++) { W(kCeSrc + i * 4, 0x1C8D0000u | i); W(kCeDst + i * 4, kCeDstFill); }
    OSSynchronizeIO();
    (void)R(kCeDst + 0xffc);

    // tutte le 13 pagine identiche viste da PRAMIN (stessa finestra da 1 MiB)
    praminWindow(kCmdBase);
    bool tablesOk = true;
    for (uint32_t a = kCmdBase; a < kCmdBase + kCeSize; a += 4) if (praminRd(a) != R(a)) { tablesOk = false; break; }
    setProperty("PS-ce-tables-ok", tablesOk ? "Yes" : "No");

    bool runlistOk = false, kicked = false, done = false, tlbOk = false;
    uint32_t gpGet = 0, semHost = 0, semCe = 0, waitedUs = 0;
    uint32_t savedUserd = rd32(NV_PFIFO_USERD_BAR1);
    uint32_t savedPmc = rd32(NV_PMC_ENABLE);
    put32("PS-ce-pmc-before", savedPmc);
    if (tablesOk) {
        // §4.3 come il Test 13: LCE2 acceso, TLB, USERD, PBDMA 2, bind e start, runlist 5
        mask32(NV_PMC_ENABLE, kCmdEngnPmc, kCmdEngnPmc);
        put32("PS-ce-pmc-after", rd32(NV_PMC_ENABLE));
        IODelay(20);
        tlbOk = waitReg(NV_MMU_CTRL, 0x00ff0000, true, 2000);
        wr32(NV_MMU_INV_PDB, (kCmdPd3 >> 12) << 4);
        wr32(NV_MMU_INV_PDB_HI, 0);
        wr32(NV_MMU_INV_TRIGGER, 0x80000001);
        tlbOk = waitReg(NV_MMU_CTRL, 0x00008000, true, 2000) && tlbOk;
        wr32(NV_PFIFO_USERD_BAR1, 0x10000000u | (kCmdUserd >> 12));
        mask32(NV_PPBDMA_13C + kCmdPbdma * 0x2000, 0x10000100, 0);
        wr32(NV_PPBDMA_INTR + kCmdPbdma * 0x2000, 0xffffffff);
        wr32(NV_PCCSR_INST + kCmdChid * 8, 0x80000000u | (kCmdInst >> 12));
        mask32(NV_PCCSR_CTRL + kCmdChid * 8, 0x400, 0x400);
        wr32(NV_PFIFO_RL_BASE, kCmdRl >> 12);
        wr32(NV_PFIFO_RL_SUBMIT, (kCmdRunl << 20) | 2);
        runlistOk = waitReg(NV_PFIFO_RL_INFO + kCmdRunl * 8, 0x00100000, false, 100000);
        engnStatus("PS-ce-engn-before");
        // §4.5-6 kick e attesa dei due semaphore
        if (runlistOk) {
            W(kCmdUserd + 0x8c, 1);
            OSSynchronizeIO();
            (void)R(kCmdUserd + 0x8c);
            kicked = true;
            for (waitedUs = 0; waitedUs <= 100000; waitedUs += 10) {
                gpGet = R(kCmdUserd + 0x88);
                semHost = R(kCeSemHost);
                semCe = R(kCeSemCe);
                if (gpGet == 1 && semHost == kCmdPayload && semCe == kCePayload) { done = true; break; }
                IODelay(10);
            }
        }
    }

    // §4.7 diagnosi, letta prima dello smontaggio (LCE2 ancora acceso)
    uint32_t pfifoIntr = rd32(NV_PFIFO_INTR), faultId = rd32(NV_PFIFO_MMU_FAULT_ID);
    uint32_t ceIntr = 0, launchErr = 0;
    put32("PS-ce-pfifo-intr", pfifoIntr);
    put32("PS-ce-pbdma-intr", rd32(NV_PPBDMA_INTR + kCmdPbdma * 0x2000));
    put32("PS-ce-runlist-info", rd32(NV_PFIFO_RL_INFO + kCmdRunl * 8));
    put32("PS-ce-pbdma-status", rd32(NV_PFIFO_RUNQ_STAT + kCmdPbdma * 4));
    put32("PS-ce-pccsr-ctrl", rd32(NV_PCCSR_CTRL + kCmdChid * 8));
    put32("PS-ce-runlist-block", rd32(NV_PFIFO_RL_BLOCK));
    if (tablesOk) {
        engnStatus("PS-ce-engn-after");
        ceIntr = rd32(NV_CE_INTR + kCeRegBase);
        launchErr = rd32(NV_CE_LAUNCHERR + kCeRegBase);
        put32("PS-ce-intr", ceIntr);
        put32("PS-ce-intr-mask", rd32(NV_CE_INTR_MASK + kCeRegBase));
        put32("PS-ce-launcherr", launchErr);
    }
    put32("PS-ce-mmu-fault", faultId);
    bool ceFault = (faultId >> kCeFaultUnit) & 1;
    if (faultId) {
        uint32_t unit = ceFault ? kCeFaultUnit : (uint32_t)__builtin_ctz(faultId);
        uint32_t fb = NV_PFIFO_FAULT_INFO + unit * 0x10;
        char info[96];
        snprintf(info, sizeof info, "unita %u inst 0x%08x va 0x%08x:%08x tipo 0x%08x",
                 unit, rd32(fb), rd32(fb + 8), rd32(fb + 4), rd32(fb + 0xc));
        setProperty("PS-ce-fault-info", info);
    }
    put32("PS-ce-gp-get", gpGet);
    put32("PS-ce-sem-host", semHost);
    put32("PS-ce-sem-ce", semCe);
    put32("PS-ce-waited-us", waitedUs);
    setProperty("PS-ce-tlb-ok", tlbOk ? "Yes" : "No");
    setProperty("PS-ce-runlist-ok", runlistOk ? "Yes" : "No");
    setProperty("PS-ce-kicked", kicked ? "Yes" : "No");

    // §4.8 confronto: destinazione = sorgente, sorgente intatta
    uint32_t match = 0, firstBad = kNoError, badValue = 0;
    bool srcIntact = true;
    for (uint32_t i = 0; i < kCeWords; i++) {
        uint32_t want = 0x1C8D0000u | i, got = R(kCeDst + i * 4);
        if (got == want) match++;
        else if (firstBad == kNoError) { firstBad = i; badValue = got; }
        if (R(kCeSrc + i * 4) != want) srcIntact = false;
    }
    put32("PS-ce-match-words", match);
    put32("PS-ce-first-bad", firstBad);
    put32("PS-ce-bad-value", badValue);
    setProperty("PS-ce-src-intact", srcIntact ? "Yes" : "No");

    // §4.9-10 smontaggio, comunque sia andata (come cmdTest), e pulizia dei soli bit accesi dal test
    bool teardownOk = true;
    if (tablesOk) {
        mask32(NV_PCCSR_CTRL + kCmdChid * 8, 0x800, 0x800);
        wr32(NV_PFIFO_PREEMPT, 0x01000000u | kCmdTsg);
        teardownOk = waitReg(NV_PFIFO_PREEMPT, 0x00100000, false, 100000) && teardownOk;
        wr32(NV_PFIFO_RL_SUBMIT, (kCmdRunl << 20) | 0);
        teardownOk = waitReg(NV_PFIFO_RL_INFO + kCmdRunl * 8, 0x00100000, false, 100000) && teardownOk;
        wr32(NV_PCCSR_INST + kCmdChid * 8, 0);
        wr32(NV_PFIFO_RL_BASE, 0);
        wr32(NV_PFIFO_USERD_BAR1, savedUserd);
        wr32(NV_PPBDMA_INTR + kCmdPbdma * 0x2000, 0xffffffff);
        teardownOk = teardownOk && rd32(NV_PCCSR_INST + kCmdChid * 8) == 0;
        uint32_t ci = rd32(NV_CE_INTR + kCeRegBase) & 0x7;   // blockpipe, nonblockpipe, launcherr
        if (ci) wr32(NV_CE_INTR + kCeRegBase, ci);
        mask32(NV_PMC_ENABLE, kCmdEngnPmc, savedPmc & kCmdEngnPmc);   // LCE2 di nuovo in reset
        put32("PS-ce-pmc-restored", rd32(NV_PMC_ENABLE));
        teardownOk = teardownOk && rd32(NV_PMC_ENABLE) == savedPmc;
        // prima del test erano 0 (controlli preliminari): si cancellano scrivendo 1
        uint32_t f = rd32(NV_PFIFO_MMU_FAULT_ID); if (f) wr32(NV_PFIFO_MMU_FAULT_ID, f);
        uint32_t p = rd32(NV_PFIFO_INTR);         if (p) wr32(NV_PFIFO_INTR, p);
        put32("PS-ce-pfifo-intr-after", rd32(NV_PFIFO_INTR));
        put32("PS-ce-mmu-fault-after", rd32(NV_PFIFO_MMU_FAULT_ID));
    }
    for (uint32_t i = 0; i < kCeSize / 4; i++) W(kCmdBase + i * 4, saved[i]);
    OSSynchronizeIO();
    bool restoreOk = true;
    for (uint32_t i = 0; i < kCeSize / 4; i++) if (R(kCmdBase + i * 4) != saved[i]) { restoreOk = false; break; }
    IOFree(saved, kCeSize);

    setProperty("PS-ce-teardown-ok", teardownOk ? "Yes" : "No");
    setProperty("PS-ce-restore-ok", restoreOk ? "Yes" : "No");
    const char *result =
        !tablesOk ? "strutture non coerenti" :
        !runlistOk ? "runlist non accettata" :
        semHost != kCmdPayload ? "canale fermo" :
        ceFault ? "fault MMU" :
        (ceIntr & 0x4) || (launchErr & 0xf) ? "errore di lancio" :
        semCe != kCePayload ? "copy engine non ha risposto" :
        (match != kCeWords || !srcIntact) ? "copia incompleta" :
        done ? "copia eseguita" : "esito incerto";
    setProperty("PS-ce-result", result);
    PSLOG("copia CE: %s (GP_GET %u, sem host 0x%08x, sem CE 0x%08x, %u us, %u/%u parole; smontaggio %s, ripristino %s)",
          result, gpGet, semHost, semCe, waitedUs, match, kCeWords, teardownOk ? "ok" : "NO", restoreOk ? "ok" : "NO");
}

// ===== 0.10.0: funzioni comuni ai Test 15 e 16 (ANALISI_10). Stessa sequenza di ceTest, divisa in passi. =====

static uint64_t nowNs() { uint64_t t, ns; clock_get_uptime(&t); absolutetime_to_nanoseconds(t, &ns); return ns; }

void PascalGPU::putK(const char *p, const char *n, uint32_t v) {
    char k[64]; snprintf(k, sizeof k, "PS-%s-%s", p, n); setProperty(k, v, 32);
}
void PascalGPU::strK(const char *p, const char *n, const char *s) {
    char k[64]; snprintf(k, sizeof k, "PS-%s-%s", p, n); setProperty(k, s);
}

bool PascalGPU::vSave(VSave &s) {
    s.buf = (uint32_t *)IOMalloc(s.size);
    if (!s.buf) return false;
    for (uint32_t i = 0; i < s.size / 4; i++) s.buf[i] = vR(s.base + i * 4);
    return true;
}
bool PascalGPU::vRestore(VSave &s) {
    if (!s.buf) return true;
    for (uint32_t i = 0; i < s.size / 4; i++) vW(s.base + i * 4, s.buf[i]);
    OSSynchronizeIO();
    bool ok = true;
    for (uint32_t i = 0; i < s.size / 4; i++) if (vR(s.base + i * 4) != s.buf[i]) { ok = false; break; }
    IOFree(s.buf, s.size);
    s.buf = nullptr;
    return ok;
}

// stessi controlli di ceTest: se uno fallisce non si scrive niente
const char *PascalGPU::chPrecheck(bool cmpOk) {
    uint32_t memrng = rd32(NV_PFB_MMU_LOCAL_MEMORY_RANGE);
    uint64_t vram = (uint64_t)((memrng >> 4) & 0x3f) << ((memrng & 0xf) + 20);
    if (!(rd32(NV_DEVINIT_STATUS) & 0x2)) return "POST non fatto";
    if ((vram != (2ULL << 30) && vram != (3ULL << 30) && vram != (4ULL << 30))) return "VRAM non supportata (attesi 2, 3 o 4 GiB)";
    if (rd32(NV_PBUS_BAR1_BLOCK) & 0x80000000u) return "BAR1 non in modo fisico";
    if (!cmpOk) return "confronto BAR1/PRAMIN non 6/6";
    if (rd32(NV_PCCSR_INST + kCmdChid * 8) || rd32(NV_PCCSR_CTRL + kCmdChid * 8)) return "canale 0 già in uso";
    if (rd32(NV_PFIFO_RL_BASE) != 0) return "runlist già caricata";
    if (!((rd32(NV_PFIFO_RUNQ_MAP + kCmdPbdma * 4) >> kCmdRunl) & 1)) return "PBDMA 2 non serve la runlist 5";
    if (rd32(NV_PFIFO_RUNQ_STAT + kCmdPbdma * 4) & 0xe000) return "PBDMA 2 occupata";
    if (rd32(NV_PFIFO_RL_INFO + kCmdRunl * 8) & 0x00100000) return "aggiornamento runlist in corso";
    if (rd32(NV_PFIFO_USERD_BAR1) != 0) return "USERD BAR1 già impostato";
    if (rd32(NV_PFIFO_RL_BLOCK) & (1u << kCmdRunl)) return "runlist 5 bloccata";
    if (rd32(NV_PFIFO_INTR) != 0) return "interrupt PFIFO pendenti";
    if (rd32(NV_PFIFO_MMU_FAULT_ID) != 0) return "fault MMU pendente";
    if (rd32(NV_PMC_ENABLE) & kCmdEngnPmc) return "LCE2 già acceso";
    return nullptr;
}

// una voce da 8 byte di una tabella delle pagine da 4 KiB
void PascalGPU::ptSet(uint32_t pt, uint32_t idx, uint64_t addr, uint64_t flags) {
    uint64_t pte = (addr >> 4) | flags;
    vW(pt + idx * 8, (uint32_t)pte);
    vW(pt + idx * 8 + 4, (uint32_t)(pte >> 32));
}

// §2: azzera le 15 pagine, tabelle (PD0[8..10] -> PT, PT2, PT3), mappa identica delle strutture,
// blocco istanza/RAMFC e runlist come cmdTest. Le aree dati le mappa il chiamante.
void PascalGPU::chBuild() {
    for (uint32_t a = kCmdBase; a < kCmdBase + kChSize; a += 4) vW(a, 0);
    vW(kCmdPd3, gp100Pde(kCmdPd2));
    vW(kCmdPd2, gp100Pde(kCmdPd1));
    vW(kCmdPd1, gp100Pde(kCmdPd0));
    vW(kCmdPd0 + 8 * 16 + 8, gp100Pde(kCmdPt));      // byte 8-15: tabella da 4 KiB
    vW(kCmdPd0 + 9 * 16 + 8, gp100Pde(kChPt2));
    vW(kCmdPd0 + 10 * 16 + 8, gp100Pde(kChPt3));
    for (uint32_t i = 0; i < kChPages; i++) ptSet(kCmdPt, i, kCmdBase + i * 0x1000, 1);
    vW(kCmdInst + 0x200, kCmdPd3 | (1u << 10) | (1u << 11));
    vW(kCmdInst + 0x208, 0xffffffffu);
    vW(kCmdInst + 0x20c, 0x0001ffffu);
    static const struct { uint32_t off, val; } ramfc[] = {     // gk104_chan_ramfc_write
        { 0x08, kCmdUserd }, { 0x0c, 0 }, { 0x10, 0x0000face }, { 0x30, 0xfffff902 },
        { 0x48, kCmdGpfifo }, { 0x4c, 9u << 16 }, { 0x84, 0x20400000 }, { 0x94, 0x30000fff },
        { 0x9c, 0x00000100 }, { 0xac, 0x0000001f }, { 0xb8, 0xf8000000 }, { 0xe4, 0 },
        { 0xe8, kCmdChid }, { 0xf8, 0x10003080 }, { 0xfc, 0x10000010 },
    };
    for (const auto &r : ramfc) vW(kCmdInst + r.off, r.val);
    vW(kCmdRl + 0x0, (1u << 26) | (128u << 18) | (3u << 14) | 0x2000u | kCmdTsg);
    vW(kCmdRl + 0x4, 0);
    vW(kCmdRl + 0x8, kCmdChid);
    vW(kCmdRl + 0xc, kCmdInst >> 12);
}

// segmento 0: semaphore dell'host da 16 byte (slot 0, con timestamp) e SET_OBJECT sul sottocanale 4
uint32_t PascalGPU::pbSeg0(uint32_t at) {
    const uint32_t w[] = { pbHdr(0, 0x010, 4), 0, semSlot(0), kHostPayload, 0x2u /* RELEASE, 16 byte */,
                           pbHdr(kCeSubc, 0x000, 1), kCeClass };
    for (uint32_t i = 0; i < 7; i++) vW(at + i * 4, w[i]);
    return 7;
}
// una copia del copy engine, a righe da 4 KiB, con semaphore a quattro parole sullo slot indicato
uint32_t PascalGPU::pbCopy(uint32_t at, uint32_t slot, uint32_t src, uint32_t dst, uint32_t lines) {
    const uint32_t w[] = { pbHdr(kCeSubc, 0x240, 3), 0, semSlot(slot), slotPayload(slot),
                           pbHdr(kCeSubc, 0x400, 8), 0, src, 0, dst, 0x1000, 0x1000, 0x1000, lines,
                           pbHdr(kCeSubc, 0x300, 1), kChLaunch4 };
    for (uint32_t i = 0; i < 15; i++) vW(at + i * 4, w[i]);
    return 15;
}
void PascalGPU::gpEntry(uint32_t i, uint32_t seg, uint32_t words) {
    vW(kCmdGpfifo + i * 8, seg);
    vW(kCmdGpfifo + i * 8 + 4, words << 10);
}

// le 15 pagine di strutture identiche viste da PRAMIN
bool PascalGPU::chTablesOk() {
    praminWindow(kCmdBase);
    for (uint32_t a = kCmdBase; a < kCmdBase + kChSize; a += 4) if (praminRd(a) != vR(a)) return false;
    return true;
}

// §4.3 di ANALISI_09: LCE2 acceso, TLB, USERD, PBDMA 2, bind e start del canale, runlist 5
bool PascalGPU::chStart(const char *p, bool *tlbOk) {
    mask32(NV_PMC_ENABLE, kCmdEngnPmc, kCmdEngnPmc);
    putK(p, "pmc-after", rd32(NV_PMC_ENABLE));
    IODelay(20);
    bool t = waitReg(NV_MMU_CTRL, 0x00ff0000, true, 2000);
    wr32(NV_MMU_INV_PDB, (kCmdPd3 >> 12) << 4);
    wr32(NV_MMU_INV_PDB_HI, 0);
    wr32(NV_MMU_INV_TRIGGER, 0x80000001);
    *tlbOk = waitReg(NV_MMU_CTRL, 0x00008000, true, 2000) && t;
    wr32(NV_PFIFO_USERD_BAR1, 0x10000000u | (kCmdUserd >> 12));
    mask32(NV_PPBDMA_13C + kCmdPbdma * 0x2000, 0x10000100, 0);
    wr32(NV_PPBDMA_INTR + kCmdPbdma * 0x2000, 0xffffffff);
    wr32(NV_PCCSR_INST + kCmdChid * 8, 0x80000000u | (kCmdInst >> 12));
    mask32(NV_PCCSR_CTRL + kCmdChid * 8, 0x400, 0x400);
    wr32(NV_PFIFO_RL_BASE, kCmdRl >> 12);
    wr32(NV_PFIFO_RL_SUBMIT, (kCmdRunl << 20) | 2);
    return waitReg(NV_PFIFO_RL_INFO + kCmdRunl * 8, 0x00100000, false, 100000);
}

// kick: GP_PUT = put via BAR1, poi attesa (max 100 ms) di GP_GET = put e degli slot [first, last]
bool PascalGPU::chKick(uint32_t put, uint32_t first, uint32_t last, uint32_t *waitedUs) {
    vW(kCmdUserd + 0x8c, put);
    OSSynchronizeIO();
    (void)vR(kCmdUserd + 0x8c);
    for (uint32_t t = 0; t <= 100000; t += 10) {
        bool ok = vR(kCmdUserd + 0x88) == put;
        for (uint32_t k = first; ok && k <= last; k++) ok = vR(semSlot(k)) == slotPayload(k);
        if (ok) { *waitedUs = t; return true; }
        IODelay(10);
    }
    *waitedUs = 100000;
    return false;
}

uint64_t PascalGPU::semTs(uint32_t k) { return (uint64_t)vR(semSlot(k) + 8) | ((uint64_t)vR(semSlot(k) + 12) << 32); }

// tempo tra due slot in ns (0 se mancano) e velocità corrispondente in MB/s (10^6 byte/s)
void PascalGPU::putSpan(const char *p, const char *name, uint32_t a, uint32_t b, uint32_t bytes) {
    uint64_t ta = semTs(a), tb = semTs(b);
    uint32_t ns = (vR(semSlot(a)) == slotPayload(a) && vR(semSlot(b)) == slotPayload(b) && tb > ta)
                  ? (uint32_t)((tb - ta) > 0xffffffffull ? 0xffffffffu : (tb - ta)) : 0;
    char n[48];
    snprintf(n, sizeof n, "%s-ns", name); putK(p, n, ns);
    snprintf(n, sizeof n, "%s-mbs", name); putK(p, n, ns ? (uint32_t)((uint64_t)bytes * 1000ull / ns) : 0);
}

// diagnosi letta prima dello smontaggio (LCE2 ancora acceso). Restituisce i bit utili per l'esito.
void PascalGPU::chDiag(const char *p, bool started, ChDiag *d) {
    d->pfifo = rd32(NV_PFIFO_INTR);
    d->fault = rd32(NV_PFIFO_MMU_FAULT_ID);
    putK(p, "pfifo-intr", d->pfifo);
    putK(p, "pbdma-intr", rd32(NV_PPBDMA_INTR + kCmdPbdma * 0x2000));
    putK(p, "runlist-info", rd32(NV_PFIFO_RL_INFO + kCmdRunl * 8));
    putK(p, "pbdma-status", rd32(NV_PFIFO_RUNQ_STAT + kCmdPbdma * 4));
    putK(p, "pccsr-ctrl", rd32(NV_PCCSR_CTRL + kCmdChid * 8));
    putK(p, "gp-get", vR(kCmdUserd + 0x88));
    if (started) {
        char k[48]; snprintf(k, sizeof k, "PS-%s-engn-after", p); engnStatus(k);
        d->ceIntr = rd32(NV_CE_INTR + kCeRegBase);
        d->launchErr = rd32(NV_CE_LAUNCHERR + kCeRegBase);
        putK(p, "ce-intr", d->ceIntr);
        putK(p, "ce-launcherr", d->launchErr);
    }
    putK(p, "mmu-fault", d->fault);
    if (d->fault) {
        uint32_t unit = ((d->fault >> kCeFaultUnit) & 1) ? kCeFaultUnit : (uint32_t)__builtin_ctz(d->fault);
        uint32_t fb = NV_PFIFO_FAULT_INFO + unit * 0x10;
        char info[96];
        snprintf(info, sizeof info, "unita %u inst 0x%08x va 0x%08x:%08x tipo 0x%08x",
                 unit, rd32(fb), rd32(fb + 8), rd32(fb + 4), rd32(fb + 0xc));
        strK(p, "fault-info", info);
    }
    char sl[kChSlots * 9 + 1]; uint32_t pos = 0;
    for (uint32_t k = 0; k < kChSlots; k++)
        pos += (uint32_t)snprintf(sl + pos, sizeof sl - pos, "%s%08x", k ? " " : "", vR(semSlot(k)));
    strK(p, "slots", sl);
}

// smontaggio come ceTest, comunque sia andata; pulisce solo i bit che il test può aver acceso
bool PascalGPU::chStop(const char *p, uint32_t savedPmc, uint32_t savedUserd) {
    bool ok = true;
    mask32(NV_PCCSR_CTRL + kCmdChid * 8, 0x800, 0x800);
    wr32(NV_PFIFO_PREEMPT, 0x01000000u | kCmdTsg);
    ok = waitReg(NV_PFIFO_PREEMPT, 0x00100000, false, 100000) && ok;
    wr32(NV_PFIFO_RL_SUBMIT, (kCmdRunl << 20) | 0);
    ok = waitReg(NV_PFIFO_RL_INFO + kCmdRunl * 8, 0x00100000, false, 100000) && ok;
    wr32(NV_PCCSR_INST + kCmdChid * 8, 0);
    wr32(NV_PFIFO_RL_BASE, 0);
    wr32(NV_PFIFO_USERD_BAR1, savedUserd);
    wr32(NV_PPBDMA_INTR + kCmdPbdma * 0x2000, 0xffffffff);
    ok = ok && rd32(NV_PCCSR_INST + kCmdChid * 8) == 0;
    uint32_t ci = rd32(NV_CE_INTR + kCeRegBase) & 0x7;
    if (ci) wr32(NV_CE_INTR + kCeRegBase, ci);
    mask32(NV_PMC_ENABLE, kCmdEngnPmc, savedPmc & kCmdEngnPmc);
    putK(p, "pmc-restored", rd32(NV_PMC_ENABLE));
    ok = ok && rd32(NV_PMC_ENABLE) == savedPmc;
    uint32_t f = rd32(NV_PFIFO_MMU_FAULT_ID); if (f) wr32(NV_PFIFO_MMU_FAULT_ID, f);
    uint32_t i = rd32(NV_PFIFO_INTR);         if (i) wr32(NV_PFIFO_INTR, i);
    putK(p, "pfifo-intr-after", rd32(NV_PFIFO_INTR));
    putK(p, "mmu-fault-after", rd32(NV_PFIFO_MMU_FAULT_ID));
    return ok;
}

static const char *chResult(bool tablesOk, bool runlistOk, bool hostOk, const ChDiag &d, bool ceOk, bool dataOk) {
    return !tablesOk ? "strutture non coerenti" :
           !runlistOk ? "runlist non accettata" :
           !hostOk ? "canale fermo" :
           d.fault ? "fault MMU" :
           ((d.ceIntr & 0x4) || (d.launchErr & 0xf)) ? "errore di lancio" :
           !ceOk ? "copy engine non ha finito" :
           !dataOk ? "dati diversi" : nullptr;
}

// ===== Test 15 (ANALISI_10 §3): coda di 5 voci GPFIFO, kick in due tempi, 4 copie da 512 KiB =====
void PascalGPU::qTest(volatile uint8_t *bar1, bool cmpOk) {
    const char *P = "q";
    if (!testEnabled("-ppostq")) { if (!fCmdFlag) setProperty("PS-q-enabled", "No"); return; }
    setProperty("PS-q-enabled", "Yes");
    fV = (volatile uint32_t *)bar1;
    const char *fail = chPrecheck(cmpOk);
    VSave sCh = { kCmdBase, kChSize, nullptr }, sData = { kQSrc, 2 * kQBytes, nullptr };   // sorgente + destinazione contigue
    uint64_t t0 = nowNs();
    if (!fail && !(vSave(sCh) && vSave(sData))) fail = "memoria";
    if (fail) {
        if (sCh.buf) IOFree(sCh.buf, sCh.size);
        if (sData.buf) IOFree(sData.buf, sData.size);
        strK(P, "precheck", fail); strK(P, "result", "non eseguito"); PSLOG("coda: %s", fail);
        return;
    }
    putK(P, "io-save-ms", (uint32_t)((nowNs() - t0) / 1000000));
    strK(P, "precheck", "ok");

    chBuild();
    for (uint32_t i = 0; i < 512; i++) { ptSet(kChPt2, i, kQSrc + i * 0x1000, 1); ptSet(kChPt3, i, kQDst + i * 0x1000, 1); }
    uint32_t w = pbSeg0(kCmdPb);
    gpEntry(0, kCmdPb, w);
    for (uint32_t i = 1; i <= kQCopies; i++) {
        uint32_t seg = kCmdPb + 0x100 * i, off = (i - 1) * kQChunk;
        gpEntry(i, seg, pbCopy(seg, i, kQSrc + off, kQDst + off, kQChunk / 0x1000));
    }
    for (uint32_t j = 0; j < kQBytes / 4; j++) { vW(kQSrc + j * 4, qPat(j)); vW(kQDst + j * 4, kFill); }
    OSSynchronizeIO();
    (void)vR(kQDst + kQBytes - 4);
    bool tablesOk = chTablesOk();
    strK(P, "tables-ok", tablesOk ? "Yes" : "No");

    bool runlistOk = false, tlbOk = false, k1 = false, k2 = false;
    uint32_t w1 = 0, w2 = 0;
    uint32_t savedUserd = rd32(NV_PFIFO_USERD_BAR1), savedPmc = rd32(NV_PMC_ENABLE);
    putK(P, "pmc-before", savedPmc);
    if (tablesOk) {
        runlistOk = chStart(P, &tlbOk);
        if (runlistOk) k1 = chKick(3, 0, 2, &w1);            // voci 0-2: avvio + copie 1 e 2
        if (k1) k2 = chKick(5, 3, 4, &w2);                    // voci 3-4: copie 3 e 4
    }
    strK(P, "tlb-ok", tlbOk ? "Yes" : "No");
    strK(P, "runlist-ok", runlistOk ? "Yes" : "No");
    strK(P, "kick1-ok", k1 ? "Yes" : "No");
    strK(P, "kick2-ok", k2 ? "Yes" : "No");
    putK(P, "kick1-us", w1); putK(P, "kick2-us", w2);
    ChDiag d = {};
    chDiag(P, tablesOk, &d);
    bool hostOk = vR(semSlot(0)) == kHostPayload;       // prima del ripristino della VRAM
    putSpan(P, "copy1", 0, 1, kQChunk);    // con l'avvio del copy engine
    putSpan(P, "copy2", 1, 2, kQChunk);    // copia consecutiva nella coda
    putSpan(P, "copy4", 3, 4, kQChunk);    // copia consecutiva dopo il secondo kick

    t0 = nowNs();
    uint32_t match = 0, firstBad = kNoError, badValue = 0;
    bool srcIntact = true;
    for (uint32_t j = 0; j < kQBytes / 4; j++) {
        uint32_t got = vR(kQDst + j * 4);
        if (got == qPat(j)) match++; else if (firstBad == kNoError) { firstBad = j; badValue = got; }
        if (srcIntact && vR(kQSrc + j * 4) != qPat(j)) srcIntact = false;
    }
    putK(P, "io-verify-ms", (uint32_t)((nowNs() - t0) / 1000000));
    putK(P, "match-words", match); putK(P, "first-bad", firstBad); putK(P, "bad-value", badValue);
    strK(P, "src-intact", srcIntact ? "Yes" : "No");

    bool teardownOk = tablesOk ? chStop(P, savedPmc, savedUserd) : true;
    bool restoreOk = vRestore(sData);
    restoreOk = vRestore(sCh) && restoreOk;
    strK(P, "teardown-ok", teardownOk ? "Yes" : "No");
    strK(P, "restore-ok", restoreOk ? "Yes" : "No");
    const char *r = chResult(tablesOk, runlistOk, hostOk, d, k1 && k2, match == kQBytes / 4 && srcIntact);
    strK(P, "result", r ? r : "coda eseguita");
    PSLOG("coda: %s (kick %s/%s, %u/%u parole; smontaggio %s, ripristino %s)", r ? r : "coda eseguita",
          k1 ? "ok" : "NO", k2 ? "ok" : "NO", match, kQBytes / 4, teardownOk ? "ok" : "NO", restoreOk ? "ok" : "NO");
}

// ===== Test 16 (ANALISI_10 §4): RAM del Mac -> VRAM -> RAM del Mac, 512 KiB per verso =====
void PascalGPU::sysTest(volatile uint8_t *bar1, bool cmpOk) {
    const char *P = "sys";
    if (!testEnabled("-ppostsys")) { if (!fCmdFlag) setProperty("PS-sys-enabled", "No"); return; }
    setProperty("PS-sys-enabled", "Yes");
    fV = (volatile uint32_t *)bar1;
    const char *fail = chPrecheck(cmpOk);
    if (!fail && !(fPci->configRead16(kIOPCIConfigCommand) & 0x4)) fail = "bus master spento";

    // buffer di 1 MiB nella RAM, contiguo e sotto i 4 GiB; indirizzo per la GPU da IODMACommand
    IOBufferMemoryDescriptor *hb = nullptr;
    IODMACommand *dma = nullptr;
    uint64_t bus = 0;
    if (!fail) {
        hb = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                 kIODirectionInOut | kIOMemoryPhysicallyContiguous, kSysBuf, 0x00000000FFFFF000ULL);
        if (!hb || hb->prepare() != kIOReturnSuccess) { fail = "buffer RAM"; OSSafeReleaseNULL(hb); }
    }
    if (!fail) {
        dma = IODMACommand::withSpecification(kIODMACommandOutputHost64, 32, 0, IODMACommand::kMapped, 0, 4096);
        IODMACommand::Segment64 seg = {};
        UInt32 n = 1; UInt64 off = 0;
        if (!dma || dma->setMemoryDescriptor(hb) != kIOReturnSuccess ||
            dma->genIOVMSegments(&off, &seg, &n) != kIOReturnSuccess) fail = "IODMACommand";
        else if (n != 1 || seg.fLength != kSysBuf || (seg.fIOVMAddr & 0xfff) || seg.fIOVMAddr + kSysBuf > (1ULL << 32))
            fail = "buffer non contiguo";
        else bus = seg.fIOVMAddr;
    }
    VSave sCh = { kCmdBase, kChSize, nullptr }, sV = { kSysV, kSysHalf, nullptr };
    if (!fail && !(vSave(sCh) && vSave(sV))) fail = "memoria";
    if (fail) {
        if (sCh.buf) IOFree(sCh.buf, sCh.size);
        if (sV.buf) IOFree(sV.buf, sV.size);
        if (dma) { dma->clearMemoryDescriptor(); dma->release(); }
        if (hb) { hb->complete(); hb->release(); }
        strK(P, "precheck", fail); strK(P, "result", "non eseguito"); PSLOG("RAM<->VRAM: %s", fail);
        return;
    }
    strK(P, "precheck", "ok");
    putK(P, "bus-addr", (uint32_t)bus);
    volatile uint32_t *h = (volatile uint32_t *)hb->getBytesNoCopy();
    const uint32_t half = kSysHalf / 4;
    for (uint32_t j = 0; j < half; j++) { h[j] = qPat(j); h[half + j] = kFill; }

    chBuild();
    for (uint32_t k = 0; k < kSysBuf / 0x1000; k++) ptSet(kCmdPt, 256 + k, bus + (uint64_t)k * 0x1000, kPteSys);
    for (uint32_t i = 0; i < kSysHalf / 0x1000; i++) ptSet(kChPt2, i, kSysV + i * 0x1000, 1);
    for (uint32_t j = 0; j < half; j++) vW(kSysV + j * 4, kFill);
    uint32_t w = pbSeg0(kCmdPb);
    gpEntry(0, kCmdPb, w);
    gpEntry(1, kCmdPb + 0x100, pbCopy(kCmdPb + 0x100, 1, kSysVaH0, kSysV, kSysHalf / 0x1000));   // RAM -> VRAM
    gpEntry(2, kCmdPb + 0x200, pbCopy(kCmdPb + 0x200, 2, kSysV, kSysVaH1, kSysHalf / 0x1000));   // VRAM -> RAM
    OSSynchronizeIO();
    (void)vR(kSysV + kSysHalf - 4);
    bool tablesOk = chTablesOk();
    // la prima PTE di sistema riletta da PRAMIN deve puntare al nostro buffer
    bool pteOk = praminRd(kCmdPt + 256 * 8) == (uint32_t)((bus >> 4) | kPteSys) && praminRd(kCmdPt + 256 * 8 + 4) == 0;
    tablesOk = tablesOk && pteOk;
    strK(P, "tables-ok", tablesOk ? "Yes" : "No");

    bool runlistOk = false, tlbOk = false, k1 = false;
    uint32_t w1 = 0;
    uint32_t savedUserd = rd32(NV_PFIFO_USERD_BAR1), savedPmc = rd32(NV_PMC_ENABLE);
    putK(P, "pmc-before", savedPmc);
    if (tablesOk) {
        runlistOk = chStart(P, &tlbOk);
        if (runlistOk) k1 = chKick(3, 0, 2, &w1);
    }
    strK(P, "tlb-ok", tlbOk ? "Yes" : "No");
    strK(P, "runlist-ok", runlistOk ? "Yes" : "No");
    strK(P, "kick-ok", k1 ? "Yes" : "No");
    putK(P, "kick-us", w1);
    ChDiag d = {};
    chDiag(P, tablesOk, &d);
    putSpan(P, "to-vram", 0, 1, kSysHalf);     // con l'avvio del copy engine
    putSpan(P, "to-ram", 1, 2, kSysHalf);
    bool hostOk = vR(semSlot(0)) == kHostPayload;

    uint32_t vMatch = 0, hMatch = 0, firstBad = kNoError;
    bool h0Intact = true;
    for (uint32_t j = 0; j < half; j++) {
        if (vR(kSysV + j * 4) == qPat(j)) vMatch++; else if (firstBad == kNoError) firstBad = j;
        if (h[half + j] == qPat(j)) hMatch++;
        if (h[j] != qPat(j)) h0Intact = false;
    }
    putK(P, "vram-match-words", vMatch); putK(P, "ram-match-words", hMatch); putK(P, "first-bad", firstBad);
    strK(P, "src-intact", h0Intact ? "Yes" : "No");

    bool teardownOk = tablesOk ? chStop(P, savedPmc, savedUserd) : true;
    bool restoreOk = vRestore(sV);
    restoreOk = vRestore(sCh) && restoreOk;
    dma->clearMemoryDescriptor(); dma->release();
    hb->complete(); hb->release();                   // il buffer si libera solo a canale smontato
    strK(P, "teardown-ok", teardownOk ? "Yes" : "No");
    strK(P, "restore-ok", restoreOk ? "Yes" : "No");
    const char *r = chResult(tablesOk, runlistOk, hostOk, d, k1, vMatch == half && hMatch == half && h0Intact);
    strK(P, "result", r ? r : "copie eseguite");
    PSLOG("RAM<->VRAM: %s (VRAM %u/%u, RAM %u/%u; smontaggio %s, ripristino %s)", r ? r : "copie eseguite",
          vMatch, half, hMatch, half, teardownOk ? "ok" : "NO", restoreOk ? "ok" : "NO");
}

// ===== Test 17 (ANALISI_12): ricognizione di SEC2 e del GR, senza firmware =====
// Scritture: bit 12 (GR) e 14 (SEC2) di PMC_ENABLE, rimessi com'erano; selettore d'indice di 0x100cd0/0x100cd4,
// rimesso com'era. Tutto il resto sono letture.
static constexpr uint32_t kGrPmc   = 1u << 12;     // PTOP (Test 11): GR reset 12
static constexpr uint32_t kSec2Pmc = 1u << 14;     // PTOP (Test 11): SEC2 reset 14
static constexpr uint32_t NV_SEC2  = 0x087000, NV_FECS = 0x409000, NV_GPCCS = 0x41a000;
static constexpr uint32_t NV_PFB_VPR_INFO = 0x100cd0, NV_PFB_WPR_INFO = 0x100cd4;

void PascalGPU::grRecon() {
    const char *P = "gr";
    if (!testEnabled("-ppostgr")) { if (!fCmdFlag) setProperty("PS-gr-enabled", "No"); return; }
    setProperty("PS-gr-enabled", "Yes");
    const char *fail = nullptr;
    uint32_t pmc = rd32(NV_PMC_ENABLE);
    if (!(rd32(NV_DEVINIT_STATUS) & 0x2)) fail = "POST non fatto";
    else if (pmc & (kGrPmc | kSec2Pmc)) fail = "GR or SEC2 already active";
    else if (rd32(NV_PFIFO_INTR) != 0) fail = "interrupt PFIFO pendenti";
    if (fail) { strK(P, "precheck", fail); strK(P, "result", "non eseguito"); PSLOG("ricognizione GR: %s", fail); return; }
    strK(P, "precheck", "ok");
    putK(P, "pmc-before", pmc);

    // §2.2 accensione di GR e SEC2
    mask32(NV_PMC_ENABLE, kGrPmc | kSec2Pmc, kGrPmc | kSec2Pmc);
    (void)rd32(NV_PMC_ENABLE);
    IODelay(20);
    putK(P, "pmc-after", rd32(NV_PMC_ENABLE));

    // §1.1 firma: registro di debug di SEC2 (gm200_flcn_fw_signature, gp102_sec2_flcn.debug = 0x408)
    uint32_t dbg = rd32(NV_SEC2 + 0x408);
    putK(P, "sec2-debug", dbg);
    strK(P, "signature", (dbg & 0xfff00000u) == 0xbad00000u ? "illeggibile" : (dbg & 0x00100000) ? "debug" : "produzione");

    // §1.2 stato dei falcon
    static const struct { const char *name; uint32_t base; } fl[] = {
        { "SEC2", NV_SEC2 }, { "FECS", NV_FECS }, { "GPCCS", NV_GPCCS }, { "PMU", PMU },
    };
    static const uint32_t regs[] = { 0x100, 0x108, 0x12c, 0x240, 0x040, 0x044 };   // CPUCTL HWCFG HWCFG1 SCTL MBOX0 MBOX1
    char buf[400]; uint32_t pos = 0;
    for (const auto &f : fl) {
        pos += (uint32_t)snprintf(buf + pos, sizeof buf - pos, "%s%s", pos ? " | " : "", f.name);
        for (uint32_t r : regs) pos += (uint32_t)snprintf(buf + pos, sizeof buf - pos, " %08x", rd32(f.base + r));
        if (pos >= sizeof buf) break;
    }
    strK(P, "falcons", buf);
    // dimensioni IMEM/DMEM (HWCFG: bit 8:0 e 17:9, blocchi da 256 byte), come nouveau nvkm_falcon_oneinit
    pos = 0;
    for (const auto &f : fl) {
        uint32_t h = rd32(f.base + 0x108);
        pos += (uint32_t)snprintf(buf + pos, sizeof buf - pos, "%s%s imem %u dmem %u", pos ? ", " : "", f.name,
                                  (h & 0x1ff) << 8, ((h >> 9) & 0x1ff) << 8);
    }
    strK(P, "falcon-mem", buf);

    // §1.3 code di SEC2 (gp102_sec2_flcn: cmdq 0xa00/0xa04, msgq 0xa30/0xa34)
    snprintf(buf, sizeof buf, "cmdq %08x %08x msgq %08x %08x", rd32(NV_SEC2 + 0xa00), rd32(NV_SEC2 + 0xa04),
             rd32(NV_SEC2 + 0xa30), rd32(NV_SEC2 + 0xa34));
    strK(P, "sec2-queues", buf);

    // §1.4 topologia (gf100_gr_oneinit: 0x409604, GPC_UNIT(i, 0x2608))
    uint32_t r604 = rd32(0x409604);
    putK(P, "409604", r604);
    putK(P, "gpc-nr", r604 & 0x1f);
    putK(P, "rop-nr", (r604 >> 16) & 0x1f);
    snprintf(buf, sizeof buf, "%08x %08x", rd32(0x500000 + 0x2608), rd32(0x508000 + 0x2608));
    strK(P, "tpc", buf);

    // §1.5 VPR e WPR: selettore d'indice nei bit bassi, rimesso com'era alla fine
    uint32_t vprSaved = rd32(NV_PFB_VPR_INFO), wprSaved = rd32(NV_PFB_WPR_INFO);
    wr32(NV_PFB_VPR_INFO, 0x2);                                // gp102_fb_vpr_scrub_required
    bool scrub = (rd32(NV_PFB_VPR_INFO) & 0x10) != 0;
    strK(P, "vpr-scrub", scrub ? "Yes" : "No");
    char v[120], w[120]; uint32_t pv = 0, pw = 0;
    for (uint32_t i = 0; i < 4; i++) {
        wr32(NV_PFB_VPR_INFO, i); pv += (uint32_t)snprintf(v + pv, sizeof v - pv, "%s%08x", i ? " " : "", rd32(NV_PFB_VPR_INFO));
        wr32(NV_PFB_WPR_INFO, i); pw += (uint32_t)snprintf(w + pw, sizeof w - pw, "%s%08x", i ? " " : "", rd32(NV_PFB_WPR_INFO));
    }
    wr32(NV_PFB_VPR_INFO, vprSaved);
    wr32(NV_PFB_WPR_INFO, wprSaved);
    strK(P, "vpr-info", v);
    strK(P, "wpr-info", w);
    putK(P, "vpr-wpr-restored-ok", rd32(NV_PFB_VPR_INFO) == vprSaved && rd32(NV_PFB_WPR_INFO) == wprSaved);

    // §2.5 GR e SEC2 di nuovo in reset
    mask32(NV_PMC_ENABLE, kGrPmc | kSec2Pmc, pmc & (kGrPmc | kSec2Pmc));
    uint32_t after = rd32(NV_PMC_ENABLE);
    putK(P, "pmc-restored", after);
    const char *r = after != pmc ? "PMC_ENABLE non ripristinato" : "ricognizione eseguita";
    strK(P, "result", r);
    PSLOG("ricognizione GR: %s (firma %s, GPC %u, VPR scrub %s)", r,
          (dbg & 0x00100000) ? "debug" : "produzione", r604 & 0x1f, scrub ? "si" : "no");
}

// ===== Test 18 (ANALISI_13): scrubber della VPR, firmware HS NVIDIA sul falcon NVDEC =====
// Come nouveau gp102_fb_vpr_scrub -> nvkm_falcon_fw_boot(gm200_flcn_fw) su gm107_nvdec_flcn.
// Firmware binary is NOT embedded in this repository; load user-supplied
// nvidia/gp102/nvdec/scrubber.bin dynamically via fwLoad (selector 2) against kFwTable.
static constexpr uint32_t NV_NVDEC  = 0x084000;    // PTOP (Test 11)
static constexpr uint32_t kNvdecPmc = 1u << 15;    // PTOP: NVDEC reset 15
static constexpr uint32_t kScrubImg = 0xd00;       // immagine (ANALISI_13 §1)

static uint32_t le32(const uint8_t *b, uint32_t off) {
    return (uint32_t)b[off] | ((uint32_t)b[off + 1] << 8) | ((uint32_t)b[off + 2] << 16) | ((uint32_t)b[off + 3] << 24);
}

void PascalGPU::vprInfo(const char *key) {
    char v[64]; uint32_t pv = 0;
    for (uint32_t i = 0; i < 4; i++) {
        wr32(NV_PFB_VPR_INFO, i);
        pv += (uint32_t)snprintf(v + pv, sizeof v - pv, "%s%08x", i ? " " : "", rd32(NV_PFB_VPR_INFO));
    }
    setProperty(key, v);
}

bool PascalGPU::vprScrubRequired() {     // gp102_fb_vpr_scrub_required
    wr32(NV_PFB_VPR_INFO, 0x2);
    return (rd32(NV_PFB_VPR_INFO) & 0x10) != 0;
}

void PascalGPU::scrubTest() {
    const char *P = "scrub";
    if (!testEnabled("-ppostscrub")) { if (!fCmdFlag) setProperty("PS-scrub-enabled", "No"); return; }
    setProperty("PS-scrub-enabled", "Yes");
    const int scrubSlot = fwSlot("nvidia/gp102/nvdec/scrubber.bin");
    OSData *scrubData = (scrubSlot >= 0 && scrubSlot < 32) ? fFw[scrubSlot] : nullptr;
    const uint8_t *fw = scrubData ? (const uint8_t *)scrubData->getBytesNoCopy() : nullptr;
    const uint32_t fwLen = scrubData ? (uint32_t)scrubData->getLength() : 0;
    const char *fail = nullptr;
    uint32_t pmc = rd32(NV_PMC_ENABLE), vprSaved = rd32(NV_PFB_VPR_INFO);

    // §1 intestazioni del file (nvkm_falcon_fw_ctor_hs), con i valori attesi di ANALISI_13
    uint32_t hdrOff = 0, dataOff = 0, sigProd = 0, loc = 0;
    if (!fw || fwLen != 3840 || le32(fw, 0) != 0x000010de) fail = "firmware non caricato o inatteso";
    else {
        hdrOff = le32(fw, 12); dataOff = le32(fw, 16);
        uint32_t dataSize = le32(fw, 20);
        uint32_t sigProdOff = le32(fw, hdrOff + 8), sigProdSize = le32(fw, hdrOff + 12);
        uint32_t pLoc = le32(fw, hdrOff + 16), pSig = le32(fw, hdrOff + 20), lh = le32(fw, hdrOff + 24);
        if (hdrOff != 0x100 || dataOff != 0x200 || dataSize != kScrubImg || sigProdSize != 16 ||
            pLoc + 4 > fwLen || pSig + 4 > fwLen || lh + 32 > fwLen) fail = "intestazione inattesa";
        else {
            loc = le32(fw, pLoc);
            sigProd = sigProdOff + le32(fw, pSig);
            // load header: non_sec 0/0x100, data 0xc00/0x100, 1 app 0x100/0xb00
            if (loc != 0xc00 || sigProd + 16 > fwLen || le32(fw, lh) != 0 || le32(fw, lh + 4) != 0x100 ||
                le32(fw, lh + 8) != 0xc00 || le32(fw, lh + 12) != 0x100 || le32(fw, lh + 16) != 1 ||
                le32(fw, lh + 20) != 0x100 || le32(fw, lh + 24) != 0xb00) fail = "load header inatteso";
        }
    }
    if (!fail && !(rd32(NV_DEVINIT_STATUS) & 0x2)) fail = "POST non fatto";
    if (!fail && (pmc & kNvdecPmc)) fail = "NVDEC già acceso";
    bool required = !fail && vprScrubRequired();
    if (!fail && !required) fail = "scrub non richiesto";
    if (fail) {
        wr32(NV_PFB_VPR_INFO, vprSaved);
        strK(P, "precheck", fail); strK(P, "result", "non eseguito"); PSLOG("scrubber: %s", fail);
        return;
    }
    vprInfo("PS-scrub-vpr-before");

    // immagine con la firma di produzione al posto giusto (nvkm_falcon_fw_patch, Test 17: produzione)
    uint8_t img[kScrubImg];
    for (uint32_t i = 0; i < kScrubImg; i++) img[i] = fw[dataOff + i];
    for (uint32_t i = 0; i < 16; i++) img[loc + i] = fw[sigProd + i];

    // §3.2 reset del falcon: NVDEC era spento (PMC bit 15 = 0), quindi basta accenderlo
    mask32(NV_PMC_ENABLE, kNvdecPmc, kNvdecPmc);
    (void)rd32(NV_PMC_ENABLE);
    bool memOk = waitReg(NV_NVDEC + 0x10c, 0x6, false, 10000);   // gm200_flcn_reset_wait_mem_scrubbing
    wr32(NV_NVDEC + 0x084, rd32(NV_PMC_BOOT_0));
    uint32_t dbg = rd32(NV_NVDEC + 0xd00), hw = rd32(NV_NVDEC + 0x108);
    putK(P, "nvdec-debug", dbg);
    putK(P, "hwcfg", hw);
    strK(P, "signature", (dbg & 0x00100000) ? "debug" : "produzione");
    if (!memOk) fail = "scrubbing della memoria del falcon non finito";
    else if (dbg & 0x00100000) fail = "falcon di debug: servirebbe l'altra firma";
    else if (((hw & 0x1ff) << 8) < 0xc00 || ((hw >> 9) & 0x1ff) << 8 < 0x100) fail = "IMEM/DMEM troppo piccole";

    bool loadOk = false, halted = false;
    uint32_t mbox0 = 0, mbox1 = 0, ms = 0, secMatch = 0;
    if (!fail) {
        strK(P, "precheck", "ok");
        // §3.3 caricamento PIO (gm200_flcn_fw_load senza blocco istanza)
        mask32(NV_NVDEC + 0x624, 0x80, 0x80);
        wr32(NV_NVDEC + 0x10c, 0);
        wr32(NV_NVDEC + 0x180, (1u << 24) | 0x000);                       // IMEM non sicura
        wr32(NV_NVDEC + 0x188, 0);
        for (uint32_t i = 0; i < 0x100; i += 4) wr32(NV_NVDEC + 0x184, le32(img, i));
        wr32(NV_NVDEC + 0x180, (1u << 28) | (1u << 24) | 0x100);          // IMEM sicura
        for (uint32_t b = 0; b < 11; b++) {
            wr32(NV_NVDEC + 0x188, 1 + b);
            for (uint32_t i = 0; i < 0x100; i += 4) wr32(NV_NVDEC + 0x184, le32(img, 0x100 + b * 0x100 + i));
        }
        wr32(NV_NVDEC + 0x1c0, (1u << 24) | 0x000);                       // DMEM (firma nei primi 16 byte)
        for (uint32_t i = 0; i < 0x100; i += 4) wr32(NV_NVDEC + 0x1c4, le32(img, 0xc00 + i));
        // §3.4 rilettura (bit 25 = lettura con auto-incremento): IMEM non sicura e DMEM devono coincidere;
        // la parte sicura può non essere leggibile, se ne pubblica solo il conteggio
        loadOk = true;
        wr32(NV_NVDEC + 0x180, (1u << 25) | 0x000);
        for (uint32_t i = 0; i < 0x100; i += 4) if (rd32(NV_NVDEC + 0x184) != le32(img, i)) loadOk = false;
        wr32(NV_NVDEC + 0x180, (1u << 25) | 0x100);
        for (uint32_t i = 0; i < 0xb00; i += 4) if (rd32(NV_NVDEC + 0x184) == le32(img, 0x100 + i)) secMatch++;
        wr32(NV_NVDEC + 0x1c0, (1u << 25) | 0x000);
        for (uint32_t i = 0; i < 0x100; i += 4) if (rd32(NV_NVDEC + 0x1c4) != le32(img, 0xc00 + i)) loadOk = false;
        strK(P, "load-verify", loadOk ? "Yes" : "No");
        putK(P, "sec-words-readback", secMatch);
        if (!loadOk) fail = "rilettura diversa";
    }
    if (!fail) {
        // §3.5 avvio (gm200_flcn_fw_boot): mailbox 0xcafebeef, BOOTVEC 0, STARTCPU; attesa HALTED (max 5 s)
        wr32(NV_NVDEC + 0x040, 0xcafebeef);
        wr32(NV_NVDEC + 0x104, 0);
        wr32(NV_NVDEC + 0x100, 0x2);
        uint64_t t0 = nowNs();
        for (uint32_t t = 0; t < 50000; t++) {
            if (rd32(NV_NVDEC + 0x100) & 0x10) { halted = true; break; }
            IODelay(100);
        }
        ms = (uint32_t)((nowNs() - t0) / 1000000);
        mbox0 = rd32(NV_NVDEC + 0x040);
        mbox1 = rd32(NV_NVDEC + 0x044);
        putK(P, "ms", ms);
        strK(P, "halted", halted ? "Yes" : "No");
        putK(P, "mbox0", mbox0);
        putK(P, "mbox1", mbox1);
        putK(P, "cpuctl", rd32(NV_NVDEC + 0x100));
        putK(P, "sctl", rd32(NV_NVDEC + 0x240));
    } else {
        strK(P, "precheck", fail);
    }

    // §3.6 esito sulla VPR, poi §3.7 NVDEC di nuovo spento e registri come prima
    bool still = vprScrubRequired();
    strK(P, "still-required", still ? "Yes" : "No");
    vprInfo("PS-scrub-vpr-after");
    wr32(NV_PFB_VPR_INFO, vprSaved);
    mask32(NV_NVDEC + 0x048, 0x3, 0);
    wr32(NV_NVDEC + 0x014, 0xffffffff);
    mask32(NV_PMC_ENABLE, kNvdecPmc, pmc & kNvdecPmc);
    uint32_t after = rd32(NV_PMC_ENABLE);
    putK(P, "pmc-restored", after);

    const char *r = fail ? "non eseguito" :
                    !halted ? "falcon non fermato" :
                    mbox0 != 0 ? "mailbox errata" :
                    still ? "VPR ancora bloccata" : "VPR sbloccata";
    strK(P, "result", r);
    PSLOG("scrubber: %s (%u ms, mbox 0x%08x 0x%08x, VPR %s, PMC 0x%08x)", fail ? fail : r, ms, mbox0, mbox1,
          still ? "bloccata" : "libera", after);
}

void PascalGPU::probeBar1() {
    static constexpr uint32_t kSampleBytes = kSampleWords * 4;
    reportBarBinds();

    fBar1 = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress1, kIOMapInhibitCache);
    if (!fBar1) {
        setProperty("PS-cmp-result", "map BAR1 fallito");
        PSLOG("BAR1: mapping non riuscito; nessuna lettura eseguita");
        return;
    }
    uint64_t length = fBar1->getLength();
    put32("PS-bar1-length-mb", (uint32_t)(length >> 20));
    if (length < 32 * 1024 * 1024 || length > UINT32_MAX || !fBar1->getVirtualAddress() ||
        fBar0Len < NV_PRAMIN + kPraminSize) {
        setProperty("PS-cmp-result", "range non valido");
        PSLOG("BAR1 %llu byte, BAR0 %u byte: intervalli non validi", (unsigned long long)length, fBar0Len);
        OSSafeReleaseNULL(fBar1);
        return;
    }

    // gli stessi sei offset del Test 8; ognuno sta dentro una finestra PRAMIN da 1 MiB
    uint32_t len = (uint32_t)length;
    uint32_t offsets[] = { 0, 4 * 1024, 1 * 1024 * 1024, 16 * 1024 * 1024,
                           (len / 2) & ~0x3u, (len - kSampleBytes) & ~0x3u };
    const uint32_t count = sizeof(offsets) / sizeof(offsets[0]);
    for (uint32_t i = 0; i < count; i++) {
        if (offsets[i] > len - kSampleBytes || (offsets[i] & (kPraminSize - 1)) + kSampleBytes > kPraminSize) {
            setProperty("PS-cmp-result", "offset non valido");
            OSSafeReleaseNULL(fBar1);
            return;
        }
    }

    volatile const uint8_t *bar1 = (volatile const uint8_t *)fBar1->getVirtualAddress();
    uint32_t savedWindow = rd32(NV_PBUS_BAR0_WINDOW);
    uint32_t matches = 0;
    for (uint32_t i = 0; i < count; i++) {
        compareSample(i, offsets[i], bar1);
        char key[32];
        snprintf(key, sizeof key, "PS-cmp-%u-match", i);
        OSString *m = OSDynamicCast(OSString, getProperty(key));
        if (m && m->isEqualTo("Yes")) matches++;
    }
    writeTest((volatile uint8_t *)bar1, matches == count);
    cmdTest((volatile uint8_t *)bar1, matches == count);
    ceTest((volatile uint8_t *)bar1, matches == count);
    qTest((volatile uint8_t *)bar1, matches == count);
    sysTest((volatile uint8_t *)bar1, matches == count);
    acrTest((volatile uint8_t *)bar1, matches == count);
    wr32(NV_PBUS_BAR0_WINDOW, savedWindow);
    uint32_t restored = rd32(NV_PBUS_BAR0_WINDOW);

    put32("PS-cmp-count", count); put32("PS-cmp-matches", matches);
    put32("PS-bar0-window-restored", restored);
    setProperty("PS-bar0-window-restore-ok", restored == savedWindow ? "Yes" : "No");
    setProperty("PS-cmp-result", matches == count ? "BAR1 = VRAM fisica" : (matches ? "parziale" : "nessuna corrispondenza"));
    PSLOG("confronto BAR1/PRAMIN: %u su %u uguali; finestra 0x1700 ripristinata a 0x%08x (%s)",
          matches, count, restored, restored == savedWindow ? "ok" : "DIVERSA");
    OSSafeReleaseNULL(fBar1);
}

// ===== 0.14.0 (ANALISI_15, fase 2): firmware caricati da pascalctl e reset della GPU senza riavvio =====
#include "sha256_01.h"
#include "fw_table_01.h"     // generato da build_14.sh da firmware/SHA256_01.txt: kFwTable[kFwCount]
#include "pmu_580_protocol.h"
static constexpr uint32_t kFwMaxSize = 512 * 1024; // V6.6: raised from 256 KiB for 300,288 B 580 PMU image

// il file viene accettato solo se dimensione e SHA-256 coincidono con una voce della tabella
IOReturn PascalGPU::fwLoad(const uint8_t *data, uint32_t len, uint64_t *slotOut) {
    if (!data || !len || len > kFwMaxSize) return kIOReturnBadArgument;
    Sha256 s; uint8_t h[32];
    sha256Init(&s); sha256Update(&s, data, len); sha256Final(&s, h);
    for (uint32_t i = 0; i < kFwCount; i++) {
        if (kFwTable[i].size != len) continue;
        bool same = true;
        for (int b = 0; b < 32; b++) if (kFwTable[i].sha[b] != h[b]) { same = false; break; }
        if (!same) continue;
        OSData *d = OSData::withBytes(data, len);
        if (!d) return kIOReturnNoMemory;
        IOLockLock(fCmdLock);
        OSSafeReleaseNULL(fFw[i]);
        fFw[i] = d;
        IOLockUnlock(fCmdLock);
        *slotOut = i;
        PSLOG("pascalctl: firmware %s caricato (%u byte, slot %u)", kFwTable[i].name, len, i);
        return kIOReturnSuccess;
    }
    PSLOG("pascalctl: firmware rifiutato (%u byte, hash sconosciuto)", len);
    return kIOReturnNotPermitted;
}

uint64_t PascalGPU::fwMask() const {
    uint64_t m = 0;
    for (uint32_t i = 0; i < kFwCount; i++) if (fFw[i]) m |= 1ull << i;
    return m;
}

// ANALISI_15 §2: DGPU._OFF / _ON (SSDT di test, _HID DGPU1000), stato PCI salvato e ripristinato, nuovo POST
IOReturn PascalGPU::resetGpu() {
    const char *P = "reset";
    if (fSession == 1) return kIOReturnBusy;                // 0.24.0: prima cp-chiudi
    if (!fCmdLock || !IOLockTryLock(fCmdLock)) return kIOReturnBusy;
    if (fSession == 1 || fCpOpening) { IOLockUnlock(fCmdLock); return kIOReturnBusy; }   // 0.42.0 review: under the lock
    fSession = 0; fCxOn = false; fCodeValid = false;
    uint64_t t0 = nowNs();
    fResetCount++;
    putK(P, "seq", fResetCount);
    // Lenovo does not expose the synthetic DGPU1000 name used by the
    // original test SSDT.  The real dGPU is PEGP under PEG0 and its ACPI
    // companion is attached to the IOPCIDevice (the PCI child is GFX0).
    // Reuse that provider relationship first; retain the DGPU1000 lookup only
    // as a compatibility fallback for the original PascalPost test platform.
    const char *acpiSource = nullptr;
    IOACPIPlatformDevice *acpi = acpiPowerDevice(&acpiSource);
    if (!acpi) {
        OSDictionary *match = IOService::nameMatching("DGPU1000");
        if (match) {
            IOService *svc = IOService::waitForMatchingService(match, 1000000000ULL);   // 1 s, non consuma match
            match->release();
            if (svc) {
                acpi = OSDynamicCast(IOACPIPlatformDevice, svc);
                if (acpi) { acpi->retain(); acpiSource = "legacy DGPU1000"; }
                svc->release();
            }
        }
    }
    if (acpiSource) strK(P, "acpi-source", acpiSource);
    const char *fail = nullptr;
    if (!acpi) fail = "dispositivo ACPI DGPU1000 non trovato";
    // A POSTed GPU may have skipped readVbios() during start().  Reload it
    // before ACPI _OFF so the no-reboot reset path remains usable.
    else if (!fRom && !readVbios()) fail = "VBIOS non leggibile";
    if (fail) {
        strK(P, "result", fail); OSSafeReleaseNULL(acpi); IOLockUnlock(fCmdLock);
        PSLOG("reset: %s", fail);
        return kIOReturnNotReady;
    }
    putK(P, "post-before", fMmio ? ((rd32(NV_DEVINIT_STATUS) >> 1) & 1) : 0);

    // §2.2 stato PCI salvato, poi il kext smette di usare la GPU
    IOReturn rSave = fPci->saveDeviceState();
    fMmio = nullptr; fBar0Len = 0;
    OSSafeReleaseNULL(fJobMap);                             // 0.29.0
    OSSafeReleaseNULL(fBar1);
    OSSafeReleaseNULL(fBar0);
    // §2.3-2.4 spegnimento e riaccensione
    IOReturn rOff = acpi->evaluateObject("_OFF");
    IOSleep(200);
    uint32_t idOff = fPci->configRead32(0);
    IOReturn rOn = acpi->evaluateObject("_ON");
    IOSleep(200);
    // §2.5 configurazione PCI di nuovo al suo posto
    IOReturn rRestore = fPci->restoreDeviceState();
    fPci->setMemoryEnable(true);
    fPci->setBusMasterEnable(true);
    // BAR1 and the copy-engine DMA mapping belong to the old GPU context.
    // They must not survive an ACPI power cycle: cp-open will rebuild the
    // System-RAM segments and page tables against the post-reset device.
    if (fCxDma) { fCxDma->clearMemoryDescriptor(); OSSafeReleaseNULL(fCxDma); }
    if (fCxBuf) { fCxBuf->complete(); OSSafeReleaseNULL(fCxBuf); }
    fCxOn = false;
    uint32_t idOn = fPci->configRead32(0);
    acpi->release();
    putK(P, "acpi-off", (uint32_t)rOff); putK(P, "acpi-on", (uint32_t)rOn);
    putK(P, "pci-save", (uint32_t)rSave); putK(P, "pci-restore", (uint32_t)rRestore);
    putK(P, "pci-id-off", idOff); putK(P, "pci-id-on", idOn);

    const char *r = nullptr;
    if (idOn != 0x1c9410de && idOn != 0x1c8d10de && idOn != 0x1c9110de) { fGone = true; r = "GPU non tornata"; }
    else {
        // §2.6 BAR0 di nuovo, controllo dell'identità e del POST azzerato
        fBar0 = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
        if (fBar0) { fMmio = (volatile uint8_t *)fBar0->getVirtualAddress(); fBar0Len = (uint32_t)fBar0->getLength(); }
        uint32_t boot0 = rd32(NV_PMC_BOOT_0);
        putK(P, "boot0", boot0);
        bool postAfterOn = (rd32(NV_DEVINIT_STATUS) & 0x2) != 0;
        strK(P, "post-after-on", postAfterOn ? "Yes" : "No");
        if (!fMmio || ((boot0 >> 20) & 0x1FF) != 0x137) { fGone = true; r = "GPU non riconosciuta"; }
        else if (postAfterOn) r = "GPU non spenta (POST ancora fatto)";
        else {
            fNvMayUse = false;                              // 0.41.0: verified power-off, no DMA can be in flight
            nvDrainQuar();
            // Phase 2: reclaim quarantined contexts & clear stale PMU580/MCLK state after verified power-off
            for (uint32_t i = 0; i < kNvClients; i++) {
                if (fNvCtx[i].used && fNvCtx[i].state == kNvCtxFaulted) {
                    fNvCtx[i].used = false;
                    fNvCtx[i].state = kNvCtxFree;
                }
            }
            fPmu580Ready = false;
            fMclkBanksInited = false;
            fMclkPatramLoaded = false;
            fMclkInDrampll = false;
            fMclkHigh200 = 0;
            fPraminWin = 0xffffffffu;
            // §2.7 nuovo POST dalla VBIOS in memoria
            if (runDevinit()) {
                if (!bootFlag("-ppostnopreos")) runPreOs();
                report("dopo");
            }
            uint32_t memrng = rd32(NV_PFB_MMU_LOCAL_MEMORY_RANGE);
            uint32_t mb = (uint32_t)(((uint64_t)((memrng >> 4) & 0x3f) << ((memrng & 0xf) + 20)) >> 20);
            putK(P, "vram-mb", mb);
            putK(P, "pmc", rd32(NV_PMC_ENABLE));
            r = (rd32(NV_DEVINIT_STATUS) & 0x2) && mb >= 1024 ? "GPU spenta, riaccesa e ripostata" : "POST fallito";
        }
    }
    putK(P, "ms", (uint32_t)((nowNs() - t0) / 1000000));
    strK(P, "result", r);
    PSLOG("reset: %s (OFF 0x%x, ON 0x%x, ID spento 0x%08x, acceso 0x%08x)", r, rOff, rOn, idOff, idOn);
    IOLockUnlock(fCmdLock);
    return fGone ? kIOReturnNoDevice : kIOReturnSuccess;
}

// ===== 0.15.0 (ANALISI_16): ACR su SEC2, WPR a 0x02040000, avvio dell'RTOS di SEC2 =====
static constexpr uint32_t kAcrShadow = 0x02000000;      // ombra (pacchetto LS)
static constexpr uint32_t kAcrHalf    = 0x40000;        // 256 KiB legacy default (gp102_acr_wpr_alloc)
static constexpr uint32_t kAcrHalfMax = 0xC0000;        // V6.6: 768 KiB per half (1.5 MiB total for 580 PMU + SEC2 v2 + GR)
static constexpr uint32_t kAcrImg    = 0x4100;          // immagine di acr/ucode_load (analizza_hs_01.py)
static constexpr uint32_t kAcrDesc   = 0x2900;          // flcn_acr_desc_v1 = inizio della DMEM (data_dma_base)
static constexpr uint32_t kSec2Emem  = 0x01000000;      // gp102_sec2_flcn.emem_addr

static void wrLe32(uint8_t *b, uint32_t off, uint32_t v) {
    b[off] = (uint8_t)v; b[off + 1] = (uint8_t)(v >> 8); b[off + 2] = (uint8_t)(v >> 16); b[off + 3] = (uint8_t)(v >> 24);
}

int PascalGPU::fwSlot(const char *name) const {
    for (uint32_t i = 0; i < kFwCount; i++) if (!strcmp(kFwTable[i].name, name)) return (int)i;
    return -1;
}

// selettore 4: pacchetto WPR costruito da costruisci_wpr_01.py; accettato solo se le firme sono quelle dei
// file *_sig caricati con fw (verificati con SHA-256) e la struttura è coerente
IOReturn PascalGPU::wprLoad(const uint8_t *d, uint32_t len) {
    if (!d || len < 0x300 || len > kAcrHalfMax || (len & 3)) return kIOReturnBadArgument;
    uint32_t seen = 0, n = 0;
    for (uint32_t o = 0;; o += 24) {
        if (o + 24 > len) return kIOReturnBadArgument;
        uint32_t id = le32(d, o);
        if (id == 0xffffffffu) break;
        // 0.31.0 (ANALISI_43): ammesso anche il PMU (id 0) per la prova ACR-1 / V6.6 PMU 580
        if (++n > 11 || (id != 0 && id != 2 && id != 3 && id != 7) || (seen & (1u << id))) return kIOReturnBadArgument;
        seen |= 1u << id;
        uint32_t lsb = le32(d, o + 4);
        if ((lsb & 0xff) || lsb + 240 > len) return kIOReturnBadArgument;
        if (id == 0) {
            // V6.6: if official 580 PMU sig is loaded, verify 192-byte signature strictly
            int sp = fwSlot("nvidia/gp102/pmu/sig.bin");
            if (sp >= 0 && fFw[sp]) {
                if (fFw[sp]->getLength() != 192 || memcmp(d + lsb, fFw[sp]->getBytesNoCopy(), 192))
                    return kIOReturnNotPermitted;
            }
        } else if (id == 7) {
            // V6.6: accept either legacy sec2/sig-1.bin or 580 sec2/sig-2.bin
            int s1 = fwSlot("nvidia/gp102/sec2/sig-1.bin");
            int s2 = fwSlot("nvidia/gp102/sec2/sig-2.bin");
            bool ok1 = (s1 >= 0 && fFw[s1] && fFw[s1]->getLength() == 192 && !memcmp(d + lsb, fFw[s1]->getBytesNoCopy(), 192));
            bool ok2 = (s2 >= 0 && fFw[s2] && fFw[s2]->getLength() == 192 && !memcmp(d + lsb, fFw[s2]->getBytesNoCopy(), 192));
            if (!ok1 && !ok2) return kIOReturnNotPermitted;
        } else {
            const char *sn = id == 2 ? "nvidia/gp107/gr/fecs_sig.bin" : "nvidia/gp107/gr/gpccs_sig.bin";
            int s = fwSlot(sn);
            if (s < 0 || !fFw[s] || fFw[s]->getLength() != 192 || memcmp(d + lsb, fFw[s]->getBytesNoCopy(), 192))
                return kIOReturnNotPermitted;
        }
        uint32_t uOff = le32(d, lsb + 192), uSize = le32(d, lsb + 196), dSize = le32(d, lsb + 200);
        uint32_t bOff = le32(d, lsb + 212), bSize = le32(d, lsb + 216);
        if ((uOff & 0xfff) || uOff + uSize + dSize > len || bOff + bSize > len) return kIOReturnBadArgument;
    }
    // 0.31.0: devono esserci FECS/GPCCS/SEC2; il PMU (id 0) è ammesso in più (prova ACR-1)
    if ((seen & ((1u << 2) | (1u << 3) | (1u << 7))) != ((1u << 2) | (1u << 3) | (1u << 7))) return kIOReturnBadArgument;
    OSData *w = OSData::withBytes(d, len);
    if (!w) return kIOReturnNoMemory;
    Sha256 s; uint8_t h[32]; char hex[65];
    sha256Init(&s); sha256Update(&s, d, len); sha256Final(&s, h);
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
    IOLockLock(fCmdLock);
    OSSafeReleaseNULL(fWpr);
    fWpr = w;
    IOLockUnlock(fCmdLock);
    put32("PS-wpr-size", len);
    setProperty("PS-wpr-sha256", hex);
    PSLOG("pascalctl: pacchetto WPR caricato (%u byte, %s)", len, hex);
    return kIOReturnSuccess;
}

void PascalGPU::wprRange(uint32_t *start, uint32_t *limit) {   // gm200_acr_wpr_check (32 bit: VRAM < 4 GiB)
    uint32_t saved = rd32(NV_PFB_WPR_INFO);
    wr32(NV_PFB_WPR_INFO, 2); uint64_t s = (uint64_t)(rd32(NV_PFB_WPR_INFO) & 0xffffff00) << 8;
    wr32(NV_PFB_WPR_INFO, 3); uint64_t l = ((uint64_t)(rd32(NV_PFB_WPR_INFO) & 0xffffff00) << 8) + 0x20000;
    wr32(NV_PFB_WPR_INFO, saved);
    *start = s > 0xffffffffull ? 0xffffffffu : (uint32_t)s;
    *limit = l > 0xffffffffull ? 0xffffffffu : (uint32_t)l;
}

// ===== 0.16.0 (TEST_21/RISULTATI_01, variante B): ACR caricato come nouveau, con il bootloader acr/bl e il DMA del
// falcon attraverso un blocco istanza e una VMM nostra (gm200_flcn_fw_load con fw->inst, gm200_flcn_bind_inst,
// gm200_acr_hsfw_load_bld). Immagine dell'ACR in VRAM, mappata con VA = indirizzo fisico.
static constexpr uint32_t kAvBase = 0x02100000;              // fuori da ombra e WPR (0x02000000-0x0207FFFF)
static constexpr uint32_t kAvInst = kAvBase + 0x0000, kAvPd3 = kAvBase + 0x1000, kAvPd2 = kAvBase + 0x2000;
static constexpr uint32_t kAvPd1 = kAvBase + 0x3000, kAvPd0 = kAvBase + 0x4000, kAvPt = kAvBase + 0x5000;
static constexpr uint32_t kAvImg = kAvBase + 0x10000;        // VA = PA, 5 pagine da 4 KiB
static constexpr uint32_t kAvSize = 0x15000;                 // strutture + immagine
static constexpr uint32_t kBlCodeSize = 0x200, kBlTag = 0xfd; // acr/bl.bin: start_tag 0xfd, code_size 0x200
static constexpr uint32_t kSec2ImemLimit = 0x10000;          // HWCFG di SEC2 (Test 17): IMEM 64 KiB

// prepara blocco istanza e tabelle (gp100_vmm_join: VER2 | 64 KiB) e scrive l'immagine dell'ACR
bool PascalGPU::acrVmmBuild(const uint8_t *img, uint32_t imgLen) {
    for (uint32_t a = kAvBase; a < kAvBase + kAvSize; a += 4) vW(a, 0);
    vW(kAvPd3, gp100Pde(kAvPd2));
    vW(kAvPd2, gp100Pde(kAvPd1));
    vW(kAvPd1, gp100Pde(kAvPd0));
    uint64_t ram = 0;
    if (fAcrCfg & 0x80) {       // immagine in RAM, VA 0
        if (!fAcrRam) {
            fAcrRam = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                          kIODirectionInOut | kIOMemoryPhysicallyContiguous, 0x5000, 0x000000FFFFFFF000ULL);
            if (fAcrRam && fAcrRam->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(fAcrRam);
        }
        if (!fAcrRam) return false;
        ram = fAcrRam->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
        if (!ram || (ram & 0xfff)) return false;
        bzero(fAcrRam->getBytesNoCopy(), 0x5000);
        memcpy(fAcrRam->getBytesNoCopy(), img, imgLen);
        putK("acr", "img-ram-page", (uint32_t)(ram >> 12));
    }
    uint32_t va = ram ? 0 : kAvImg;
    vW(kAvPd0 + ((va >> 21) & 0xff) * 16 + 8, gp100Pde(kAvPt));     // byte 8-15: tabella da 4 KiB
    for (uint32_t p = 0; p < 5; p++) ptSet(kAvPt, ((va >> 12) & 0x1ff) + p, (ram ? ram : kAvImg) + p * 0x1000, ram ? kPteSys : 1);
    vW(kAvInst + 0x200, kAvPd3 | (1u << 10) | (1u << 11));
    vW(kAvInst + 0x208, 0xffffffffu);
    vW(kAvInst + 0x20c, 0x0001ffffu);
    for (uint32_t o = 0; o < imgLen; o += 4) vW(kAvImg + o, le32(img, o));
    OSSynchronizeIO();
    for (uint32_t o = 0; o < imgLen; o += 4) if (vR(kAvImg + o) != le32(img, o)) return false;
    return vR(kAvInst + 0x200) == (kAvPd3 | (1u << 10) | (1u << 11));
}

// gm200_flcn_fw_load con blocco istanza + bootloader + descrittore flcn_bl_dmem_desc_v1 in DMEM
const char *PascalGPU::acrLoadB(const uint8_t *bl, uint32_t secCodeSz, uint32_t descOff, uint32_t *bindStat) {
    // invalidazione TLB per il nuovo PDB (come chStart)
    waitReg(NV_MMU_CTRL, 0x00ff0000, true, 2000);
    wr32(NV_MMU_INV_PDB, (kAvPd3 >> 12) << 4);
    wr32(NV_MMU_INV_PDB_HI, 0);
    wr32(NV_MMU_INV_TRIGGER, 0x80000001);
    if (!waitReg(NV_MMU_CTRL, 0x00008000, true, 2000)) return "invalidazione TLB non finita";
    mask32(NV_SEC2 + 0x048, 0x1, 0x1);
    // gm200_flcn_bind_inst (target 0 = VRAM)
    mask32(NV_SEC2 + 0x604, 0x7, 0x0);
    wr32(NV_SEC2 + 0x054, (1u << 30) | (0u << 28) | (kAvInst >> 12));
    mask32(NV_SEC2 + 0x090, 0x10000, 0x10000);
    mask32(NV_SEC2 + 0x0a4, 0x8, 0x8);
    bool ok = false;
    for (uint32_t t = 0; t < 1000 && !ok; t++) {             // gm200_flcn_bind_stat(intr = true) == 5, max 10 ms
        ok = (rd32(NV_SEC2 + 0x008) & 0x8) && ((rd32(NV_SEC2 + 0x0dc) >> 12) & 7) == 5;
        if (!ok) IODelay(10);
    }
    *bindStat = rd32(NV_SEC2 + 0x0dc);
    if (!ok) return "bind del blocco istanza: stato 5 non raggiunto";
    mask32(NV_SEC2 + 0x004, 0x8, 0x8);
    mask32(NV_SEC2 + 0x058, 0x2, 0x2);
    ok = false;
    for (uint32_t t = 0; t < 1000 && !ok; t++) {             // bind_stat(false) == 0
        ok = ((rd32(NV_SEC2 + 0x0dc) >> 12) & 7) == 0;
        if (!ok) IODelay(10);
    }
    if (!ok) return "bind del blocco istanza: stato 0 non raggiunto";
    // bootloader in cima alla IMEM (code.limit - boot_size), tag boot_addr >> 8, non sicuro
    wr32(NV_SEC2 + 0x180, (1u << 24) | (kSec2ImemLimit - kBlCodeSize));
    for (uint32_t b = 0; b < kBlCodeSize / 0x100; b++) {
        wr32(NV_SEC2 + 0x188, kBlTag + b);
        for (uint32_t i = 0; i < 0x100; i += 4) wr32(NV_SEC2 + 0x184, le32(bl, b * 0x100 + i));
    }
    const uint32_t iva = (fAcrCfg & 0x80) ? 0 : kAvImg;
    // gm200_acr_hsfw_load_bld: flcn_bl_dmem_desc_v1 (76 byte, __packed) a DMEM 0
    const uint32_t d[19] = { 0, 0, 0, 0, 0, 0, 0, 0,
                             1 /* FALCON_DMAIDX_VIRT */, iva, 0 /* code_dma_base */,
                             0x000 /* non_sec_code_off */, 0x100 /* non_sec_code_size */,
                             0x100 /* sec_code_off */, secCodeSz /* sec_code_size */, 0 /* code_entry_point */,
                             iva + descOff, 0 /* data_dma_base */, 0x1000 /* data_size */ };
    wr32(NV_SEC2 + 0x1c0, (1u << 24) | 0x000);
    for (uint32_t i = 0; i < 19; i++) wr32(NV_SEC2 + 0x1c4, d[i]);
    // rilettura del bootloader e del descrittore
    wr32(NV_SEC2 + 0x180, (1u << 25) | (kSec2ImemLimit - kBlCodeSize));
    for (uint32_t i = 0; i < kBlCodeSize; i += 4) if (rd32(NV_SEC2 + 0x184) != le32(bl, i)) return "rilettura del bootloader diversa";
    wr32(NV_SEC2 + 0x1c0, (1u << 25) | 0x000);
    for (uint32_t i = 0; i < 19; i++) if (rd32(NV_SEC2 + 0x1c4) != d[i]) return "rilettura del descrittore diversa";
    return nullptr;
}

// 0.17.0: come gm200_fb_init: pagina di flush in RAM (0x100c10), pagine fittizie per i fault MMU (0x100cc8/0x100ccc,
// in VRAM come gf100_fb_oneinit: 4 KiB ciascuna, azzerate), 0x100cc4 bit 18:17 = min(0x1000 >> 16, 2) = 0
static constexpr uint32_t kFbMmuWr = 0x02120000, kFbMmuRd = 0x02121000;
static constexpr uint32_t kFbMmuWrF = 0x02140000, kFbMmuRdF = 0x02160000;   // 0.18.0: 128 KiB ciascuna
void PascalGPU::acrFbInit(bool full) {
    if (!fFlushPage) {
        fFlushPage = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                         kIODirectionInOut | kIOMemoryPhysicallyContiguous, 0x1000, 0x000000FFFFFFF000ULL);
        if (fFlushPage && fFlushPage->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(fFlushPage);
        if (fFlushPage) bzero(fFlushPage->getBytesNoCopy(), 0x1000);
    }
    if (fFlushPage) {
        uint64_t pa = fFlushPage->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);   // DisableIoMapper (ANALISI_10)
        wr32(0x100c10, (uint32_t)(pa >> 8));
        putK("acr", "flush-page", (uint32_t)(pa >> 8));
    }
    if (full) {     // traccia di nouveau (TEST_25): 100cc8, 100ccc, 100cc4, 100c14, 100c80
        for (uint32_t o = 0; o < 0x40000; o += 4) vW(kFbMmuWrF + o, 0);
        OSSynchronizeIO();
        wr32(0x100cc8, kFbMmuWrF >> 8);
        wr32(0x100ccc, kFbMmuRdF >> 8);
        mask32(0x100cc4, 0x00060000, 0x00040000);
        mask32(0x100c14, 0x00040000, 0);
        mask32(0x100c80, 0x00001800, 0x00001800);
        return;
    }
    for (uint32_t o = 0; o < 0x2000; o += 4) vW(kFbMmuWr + o, 0);
    OSSynchronizeIO();
    wr32(0x100cc8, kFbMmuWr >> 8);
    wr32(0x100ccc, kFbMmuRd >> 8);
    mask32(0x100cc4, 0x00060000, 0);
}

// 0.18.0: azzera le voci ZBC 1-15 come la traccia di nouveau (TEST_25)
void PascalGPU::acrLtcInit() {
    for (uint32_t i = 1; i < 16; i++) {
        mask32(0x17e338, 0xf, i);
        for (uint32_t r = 0x17e33c; r <= 0x17e348; r += 4) wr32(r, 0);
    }
    for (uint32_t i = 1; i < 16; i++) {
        mask32(0x17e338, 0xf, i); wr32(0x17e34c, 0);
        mask32(0x17e338, 0xf, i); wr32(0x17e204, 0);
    }
}

// 0.17.0: TRACEPC del falcon SEC2 (gm200_flcn_tracepc) e registri di stato, letti dopo che l'ACR si è fermato
void PascalGPU::acrDiag(const char *p) {
    uint32_t tidx = rd32(NV_SEC2 + 0x148);
    uint32_t nr = (tidx & 0xff0000) >> 16;
    if (nr > 16) nr = 16;
    char tr[16 * 9 + 24]; uint32_t pos = (uint32_t)snprintf(tr, sizeof tr, "tidx %08x:", tidx);
    for (uint32_t i = 0; i < nr; i++) {
        wr32(NV_SEC2 + 0x148, i);       // 0.18.0: sp, non sp << 8
        pos += (uint32_t)snprintf(tr + pos, sizeof tr - pos, " %05x", rd32(NV_SEC2 + 0x14c));
    }
    strK(p, "tracepc", tr);
    char st[160];
    snprintf(st, sizeof st, "irqstat %08x irqmask %08x exci %08x dmactl %08x curctx %08x os %08x mb1 %08x",
             rd32(NV_SEC2 + 0x008), rd32(NV_SEC2 + 0x018), rd32(NV_SEC2 + 0x16c), rd32(NV_SEC2 + 0x10c),
             rd32(NV_SEC2 + 0x050), rd32(NV_SEC2 + 0x080), rd32(NV_SEC2 + 0x044));
    strK(p, "falcon-state", st);
}

void PascalGPU::acrTest(volatile uint8_t *bar1, bool cmpOk) {
    const char *P = "acr";
    bool pio = testEnabled("-ppostacrpio");                 // variante A (0.15.0); altrimenti variante B
    fMt = testEnabled("-ppostmt") || testEnabled("-ppostmt1") || testEnabled("-ppostmt32") ||
          testEnabled("-ppostmt64") || testEnabled("-ppostmt128") || testEnabled("-ppostmt256") ||
          testEnabled("-ppostmt1024") || testEnabled("-ppostmt16384") || testEnabled("-ppostmt-minwrite") ||
          testEnabled("-ppostmt-index") || testEnabled("-ppostmt-read");
    fMtThreads = 16384; fMtDiag = 0;
    if (testEnabled("-ppostmt1")) fMtThreads = 1;
    else if (testEnabled("-ppostmt32")) fMtThreads = 32;
    else if (testEnabled("-ppostmt64")) fMtThreads = 64;
    else if (testEnabled("-ppostmt128")) fMtThreads = 128;
    else if (testEnabled("-ppostmt256")) fMtThreads = 256;
    else if (testEnabled("-ppostmt1024")) fMtThreads = 1024;
    else if (testEnabled("-ppostmt-minwrite")) { fMtThreads = 1; fMtDiag = 1; }
    else if (testEnabled("-ppostmt-index")) fMtDiag = 2;
    else if (testEnabled("-ppostmt-read")) fMtDiag = 3;
    fOpening = testEnabled("-ppostcpopen");
    bool cp = fMt || fOpening || testEnabled("-ppostcp");
    bool grch = cp || testEnabled("-ppostgrch");
    bool golden = grch || testEnabled("-ppostgolden");
    // cp-open is itself the complete session bootstrap.  The original
    // command gate only enabled ACR/FECS when an explicit -ppostacr/fecs boot
    // flag was present, so a clean boot/reset followed by selector 6 would
    // reach grchTest with "non eseguito (ACR)" and return NotReady.  Treat
    // the session-opening path as the same verified dependency chain while
    // preserving the existing explicit test flags.
    bool fecs = golden || testEnabled("-ppostfecs") || fOpening;
    bool pmuDry = testEnabled("-ppostpmudry");               // 0.31.0 (ANALISI_43): prova a vuoto bootstrap PMU
    if (!testEnabled("-ppostacr") && !pio && !fecs && !pmuDry) { if (!fCmdFlag) setProperty("PS-acr-enabled", "No"); return; }
    setProperty("PS-acr-enabled", "Yes");
    strK(P, "variant", pio ? "A (PIO)" : "B (bootloader + DMA)");
    int blSlot = fwSlot("nvidia/gp102/acr/bl.bin");
    const uint8_t *blf = (blSlot >= 0 && fFw[blSlot]) ? (const uint8_t *)fFw[blSlot]->getBytesNoCopy() : nullptr;
    fV = (volatile uint32_t *)bar1;
    // MX350 2 GiB: mirror the proven 4 GiB-top geometry at 0x7fe00000.
    // Legacy WPR uses 256 KiB halves (0x7fe00000/0x7fe40000); 580 PMU WPR (>256 KiB) uses 768 KiB halves (0x7fe00000/0x7fec0000).
    fAcrBase = 0x7fe00000u;
    const uint32_t acrHalf = (fWpr && fWpr->getLength() > kAcrHalf) ? kAcrHalfMax : kAcrHalf;
    const uint32_t aSh = fAcrBase, aWpr = fAcrBase + acrHalf;
    fAcrShadowBase = aSh; fAcrWprBase = aWpr;               // 0.46.36: per il dump WPR in fecsTest
    const char *fail = nullptr;
    bool pmuIsRtos = false;
    uint32_t pmuBldOff = 0;
    if (fWpr) {
        const uint8_t *w0 = (const uint8_t *)fWpr->getBytesNoCopy();
        uint32_t wn0 = fWpr->getLength();
        for (uint32_t o = 0; o + 24 <= wn0 && le32(w0, o) != 0xffffffffu; o += 24) {
            if (le32(w0, o) == 0u && le32(w0, o + 12) == 0u) {
                pmuIsRtos = true;
                uint32_t lsb0 = le32(w0, o + 4);
                if (lsb0 + 240 <= wn0) pmuBldOff = le32(w0, lsb0 + 212);
                break;
            }
        }
    }
    const uint32_t acrFileLen = pmuIsRtos ? 17664u : 17152u;
    const uint32_t acrImgLen  = pmuIsRtos ? 0x4300u : kAcrImg;
    const uint32_t acrDescOff = pmuIsRtos ? 0x2b00u : kAcrDesc;
    const uint32_t acrSecSz   = pmuIsRtos ? 0x2a00u : 0x2800u;
    const uint32_t acrLocExp  = pmuIsRtos ? 0x3a20u : 0x3820u;
    int slot = fwSlot(pmuIsRtos ? "nvidia/gp102/acr/ucode_load-1.bin" : "nvidia/gp102/acr/ucode_load.bin");
    const uint8_t *fw = (slot >= 0 && fFw[slot]) ? (const uint8_t *)fFw[slot]->getBytesNoCopy() : nullptr;
    strK(P, "pmu-rtos-mode", pmuIsRtos ? "Yes" : "No");
    uint32_t pmc = rd32(NV_PMC_ENABLE), vprSaved = rd32(NV_PFB_VPR_INFO), ws = 0, wl = 0;
    wprRange(&ws, &wl);
    putK(P, "wpr-start-before", ws); putK(P, "wpr-end-before", wl);
    if (!(rd32(NV_DEVINIT_STATUS) & 0x2)) fail = "POST non fatto";
    else if (!cmpOk) fail = "confronto BAR1/PRAMIN non 6/6";
    else if (!fw || fFw[slot]->getLength() != acrFileLen || le32(fw, 0) != 0x000010de) fail = pmuIsRtos ? "acr/ucode_load-1 non caricato" : "acr/ucode_load non caricato (pascalctl fw-tutti)";
    else if (!fWpr) fail = "pacchetto WPR non caricato (pascalctl wpr)";
    else if (!pio && (!blf || fFw[blSlot]->getLength() != 1280 || le32(blf, 0) != 0x000010de ||
                      le32(blf, 0x100) != kBlTag || le32(blf, 0x10c) != kBlCodeSize || le32(blf, 0x108) != 0))
        fail = "acr/bl non caricato o inatteso (pascalctl fw-tutti)";
    else if (pmc & kSec2Pmc) fail = "SEC2 already active (needs pascalctl reset)";
    else if (ws < wl) fail = "WPR già configurata (serve pascalctl reset)";
    else if (vprScrubRequired()) fail = "VPR bloccata (prima pascalctl test scrub)";
    wr32(NV_PFB_VPR_INFO, vprSaved);
    if (!fail) {    // 0.18.0: il pacchetto deve essere costruito per la WPR in uso (code_dma_base nei descrittori)
        const uint8_t *w = (const uint8_t *)fWpr->getBytesNoCopy();
        uint32_t wn = fWpr->getLength();
        for (uint32_t o = 0; o + 24 <= wn && le32(w, o) != 0xffffffffu; o += 24) {
            uint32_t lsb = le32(w, o + 4), bo = lsb + 240 <= wn ? le32(w, lsb + 212) : wn;
            if (bo > wn || wn - bo < 76) { fail = "pacchetto WPR incoerente"; break; }
            uint32_t cb = le32(w, bo + 0x24), db = le32(w, bo + 0x24 + 28);
            if (cb < aWpr || cb >= aWpr + acrHalf || db < aWpr || db >= aWpr + acrHalf) { fail = "pacchetto WPR per un altro indirizzo"; break; }
        }
    }

    // intestazioni HS (come scrubTest, valori attesi da analizza_hs_01.py)
    uint32_t dataOff = 0, sigProd = 0, loc = 0;
    if (!fail) {
        uint32_t hdrOff = le32(fw, 12); dataOff = le32(fw, 16);
        uint32_t lh = le32(fw, hdrOff + 24);
        loc = le32(fw, le32(fw, hdrOff + 16));
        sigProd = le32(fw, hdrOff + 8) + le32(fw, le32(fw, hdrOff + 20));
        if (hdrOff != 0x100 || dataOff != 0x200 || le32(fw, 20) != acrImgLen || le32(fw, hdrOff + 12) != 16 ||
            loc != acrLocExp || sigProd + 16 > acrFileLen || le32(fw, lh) != 0 || le32(fw, lh + 4) != 0x100 ||
            le32(fw, lh + 8) != acrDescOff || le32(fw, lh + 12) != 0x1000 || le32(fw, lh + 16) != 1 ||
            le32(fw, lh + 20) != 0x100 || le32(fw, lh + 24) != acrSecSz) fail = "intestazione ACR inattesa";
    }
    if (!fail && (fecs || pmuDry) && (fAcrCfg & 0x18) != 0x18) fail = "test fecs/pmu-dry richiede acr-cfg 0x1f8";
    if (fail) {
        strK(P, "precheck", fail); strK(P, "result", "non eseguito"); PSLOG("ACR: %s", fail);
        if (fecs) strK("fecs", "result", "non eseguito (ACR)");
        if (golden) strK("golden", "result", "non eseguito (ACR)");
        if (grch) strK("grch", "result", "non eseguito (ACR)");
        if (cp) strK(fMt ? "mt" : "cp", "result", "non eseguito (ACR)");
        if (pmuDry) strK("pmu", "result", "non eseguito (ACR)");
        return;
    }
    strK(P, "precheck", "ok");

    uint8_t *img = (uint8_t *)IOMalloc(acrImgLen);
    if (!img) { strK(P, "result", "memoria"); return; }
    for (uint32_t i = 0; i < acrImgLen; i++) img[i] = fw[dataOff + i];
    for (uint32_t i = 0; i < 16; i++) img[loc + i] = fw[sigProd + i];           // firma di produzione (Test 17)
    // gp102_acr_load_setup: descrittore flcn_acr_desc_v1 all'inizio della DMEM
    wrLe32(img, acrDescOff + 0x210, 1);                       // wpr_region_id
    wrLe32(img, acrDescOff + 0x21c, 2);                       // regions.no_regions
    wrLe32(img, acrDescOff + 0x220, aWpr >> 8);            // region_props[0].start_addr
    wrLe32(img, acrDescOff + 0x224, (aWpr + acrHalf) >> 8);
    wrLe32(img, acrDescOff + 0x228, 1);                       // region_id
    wrLe32(img, acrDescOff + 0x22c, 0xf);                     // read_mask
    wrLe32(img, acrDescOff + 0x230, 0xc);                     // write_mask
    wrLe32(img, acrDescOff + 0x234, 0x2);                     // client_mask
    wrLe32(img, acrDescOff + 0x238, aSh >> 8);         // shadow_mem_start_addr
    if (fAcrCfg & 0x1) {   // nvgpu gp106_acr_patch_wpr_info_to_ucode: 1 regione, maschere non impostate, blob
        wrLe32(img, acrDescOff + 0x21c, 1);
        wrLe32(img, acrDescOff + 0x22c, 0); wrLe32(img, acrDescOff + 0x230, 0); wrLe32(img, acrDescOff + 0x234, 0);
        wrLe32(img, acrDescOff + 0x214, 0);                   // wpr_offset
    }
    if (fAcrCfg & 0x3) {   // nonwpr_ucode_blob_size / _start (= ucode_blob_size / ucode_blob_base)
        wrLe32(img, acrDescOff + 0x258, acrHalf);
        wrLe32(img, acrDescOff + 0x260, aSh); wrLe32(img, acrDescOff + 0x264, 0);
    }
    put32("PS-acr-cfg-used", fAcrCfg);

    // §5.2 ombra e WPR in VRAM (memoria azzerata come nvkm_memory_new(..., zero = true))
    const uint8_t *blob = (const uint8_t *)fWpr->getBytesNoCopy();
    uint32_t blen = fWpr->getLength();
    fPraminWin = 0xffffffffu; // force fresh PRAMIN window load (auto-slides across 1 MiB boundary for 1.5 MiB WPR)
    for (uint32_t o = 0; o < 2 * acrHalf; o += 4) sW(aSh + o, o < blen ? le32(blob, o) : 0);
    OSSynchronizeIO();
    bool shadowOk = true;
    for (uint32_t o = 0; o < blen; o += 4) if (sR(aSh + o) != le32(blob, o)) { shadowOk = false; break; }
    strK(P, "shadow-verify", shadowOk ? "Yes" : "No");
    if (!shadowOk) fail = "ombra rilettura diversa";
    if (!fail && pmuIsRtos && pmuBldOff + 84u <= blen) {
        const uint32_t hwcfg = rd32(PMU + 0x108u);
        const uint32_t dmemLim = ((hwcfg >> 9) & 0x1ffu) << 8;
        putK(P, "pmu-dmem", dmemLim);
        if (dmemLim >= sizeof(pmu580_args_gp102) + 256u) {
            sW(aSh + pmuBldOff + 80u, dmemLim - (uint32_t)sizeof(pmu580_args_gp102));
            OSSynchronizeIO();
        }
    }

    if (!fail && (fAcrCfg & 0x8)) { wr32(NV_PMC_ENABLE, 0xffffffff); (void)rd32(NV_PMC_ENABLE); IODelay(100); }
    if (!fail && (fAcrCfg & 0x14)) acrFbInit((fAcrCfg & 0x10) != 0);
    if (!fail && (fAcrCfg & 0x20)) acrLtcInit();
    putK(P, "pmc-env", rd32(NV_PMC_ENABLE));
    {
        char fb[120];
        snprintf(fb, sizeof fb, "100c10 %08x 100cc4 %08x 100cc8 %08x 100ccc %08x 100c80 %08x",
                 rd32(0x100c10), rd32(0x100cc4), rd32(0x100cc8), rd32(0x100ccc), rd32(0x100c80));
        strK(P, "fb-regs", fb);
    }
    // §5.4 SEC2: accensione, reset del motore (gp102_flcn_reset_eng), caricamento PIO (variante A)
    bool loadOk = false, halted = false;
    uint32_t mbox0 = 0, mbox1 = 0, ms = 0;
    if (!fail) {
        if (fAcrCfg & 0x8) { mask32(NV_PMC_ENABLE, kSec2Pmc, 0); (void)rd32(NV_PMC_ENABLE); IODelay(20); }
        mask32(NV_PMC_ENABLE, kSec2Pmc, kSec2Pmc);
        (void)rd32(NV_PMC_ENABLE);
        bool memOk = waitReg(NV_SEC2 + 0x10c, 0x6, false, 10000);
        mask32(NV_SEC2 + 0x3c0, 0x1, 0x1); IODelay(10); mask32(NV_SEC2 + 0x3c0, 0x1, 0x0);
        memOk = waitReg(NV_SEC2 + 0x10c, 0x6, false, 10000) && memOk;
        wr32(NV_SEC2 + 0x084, rd32(NV_PMC_BOOT_0));
        if (fAcrCfg & 0x100) wr32(NV_SEC2 + 0x014, 0xffffffff);
        uint32_t dbg = rd32(NV_SEC2 + 0x408);
        putK(P, "sec2-debug", dbg);
        if (!memOk) fail = "scrubbing della memoria di SEC2 non finito";
        else if (dbg & 0x00100000) fail = "SEC2 di debug: servirebbe l'altra firma";
    }
    uint32_t bindStat = 0;
    if (!fail && !pio) {
        if (!acrVmmBuild(img, acrImgLen)) fail = "immagine o tabelle dell'ACR rilette diverse";
        else fail = acrLoadB(blf + 0x200, acrSecSz, acrDescOff, &bindStat);
        putK(P, "bind-stat", bindStat);
        loadOk = !fail;
        strK(P, "load-verify", loadOk ? "Yes" : "No");
    }
    if (!fail && pio) {
        mask32(NV_SEC2 + 0x624, 0x80, 0x80);
        wr32(NV_SEC2 + 0x10c, 0);
        wr32(NV_SEC2 + 0x180, (1u << 24) | 0x000);
        wr32(NV_SEC2 + 0x188, 0);
        for (uint32_t i = 0; i < 0x100; i += 4) wr32(NV_SEC2 + 0x184, le32(img, i));
        wr32(NV_SEC2 + 0x180, (1u << 28) | (1u << 24) | 0x100);
        for (uint32_t b = 0; b < acrSecSz / 0x100; b++) {
            wr32(NV_SEC2 + 0x188, 1 + b);
            for (uint32_t i = 0; i < 0x100; i += 4) wr32(NV_SEC2 + 0x184, le32(img, 0x100 + b * 0x100 + i));
        }
        wr32(NV_SEC2 + 0x1c0, (1u << 24) | 0x000);
        for (uint32_t i = 0; i < 0x1000; i += 4) wr32(NV_SEC2 + 0x1c4, le32(img, acrDescOff + i));
        loadOk = true;
        wr32(NV_SEC2 + 0x180, (1u << 25) | 0x000);
        for (uint32_t i = 0; i < 0x100; i += 4) if (rd32(NV_SEC2 + 0x184) != le32(img, i)) loadOk = false;
        wr32(NV_SEC2 + 0x1c0, (1u << 25) | 0x000);
        for (uint32_t i = 0; i < 0x1000; i += 4) if (rd32(NV_SEC2 + 0x1c4) != le32(img, acrDescOff + i)) loadOk = false;
        strK(P, "load-verify", loadOk ? "Yes" : "No");
        if (!loadOk) fail = "rilettura IMEM/DMEM diversa";
    }
    IOFree(img, acrImgLen);
    if (!fail) {
        // gm200_flcn_fw_boot (boot_mbox0 = 0, intr_clear = 0x10)
        wr32(NV_SEC2 + 0x040, 0xcafebeef);
        wr32(NV_SEC2 + 0x104, pio ? 0 : (kBlTag << 8));      // variante B: BOOTVEC = boot_addr del bootloader
        wr32(NV_SEC2 + 0x100, 0x2);
        uint64_t t0 = nowNs();
        for (uint32_t t = 0; t < 50000; t++) {
            if (rd32(NV_SEC2 + 0x100) & 0x10) { halted = true; break; }
            IODelay(100);
        }
        ms = (uint32_t)((nowNs() - t0) / 1000000);
        mbox0 = rd32(NV_SEC2 + 0x040); mbox1 = rd32(NV_SEC2 + 0x044);
        mask32(NV_SEC2 + 0x004, 0x10, 0x10);
        putK(P, "acr-ms", ms); strK(P, "acr-halted", halted ? "Yes" : "No");
        putK(P, "acr-mbox0", mbox0); putK(P, "acr-mbox1", mbox1);
        putK(P, "acr-sctl", rd32(NV_SEC2 + 0x240)); putK(P, "acr-cpuctl", rd32(NV_SEC2 + 0x100));
        acrDiag(P);
    }

    // stato delle intestazioni WPR nell'ombra (falcon_id:status), per capire fin dove è arrivato l'ACR
    {
        char st[96]; uint32_t pos = 0;
        for (uint32_t i = 0; i < 4; i++)
            pos += (uint32_t)snprintf(st + pos, sizeof st - pos, "%s%x:%x", i ? " " : "",
                                      sR(aSh + i * 24), sR(aSh + i * 24 + 20));
        strK(P, "shadow-status", st);
    }
    // §5.5 WPR configurata come previsto?
    wprRange(&ws, &wl);
    putK(P, "wpr-start", ws); putK(P, "wpr-end", wl);
    bool wprOk = ws == aWpr && wl == aWpr + acrHalf;
    strK(P, "wpr-ok", wprOk ? "Yes" : "No");
    if (!fail && (!halted || mbox0 != 0 || !wprOk)) {
        // Power down SEC2 cleanly so subsequent cpOpen calls do not wedge on kSec2Pmc.
        mask32(NV_PMC_ENABLE, kSec2Pmc, 0);
        (void)rd32(NV_PMC_ENABLE);
        IODelay(50);
        if ((fAcrCfg & 0x80u) && !(ws < wl)) {
            uint32_t oldCfg = fAcrCfg;
            fAcrCfg &= ~0x80u;
            put32("PS-acr-cfg", fAcrCfg);
            put32("PS-acr-auto-fallback-from", oldCfg);
            IOLog("PascalGPU: acrTest sysmem (0x%x) failed (halted=%d mbox0=0x%x wpr=%d), retrying VRAM ACR (0x%x)\n",
                  oldCfg, halted ? 1 : 0, mbox0, wprOk ? 1 : 0, fAcrCfg);
            acrTest(bar1, cmpOk);
            return;
        }
    }

    // §5.6 avvio dell'RTOS di SEC2 (nvkm_sec2_init + nvkm_falcon_v1_start) e messaggio di init
    bool gotMsg = false;
    if (!fail && halted && mbox0 == 0 && wprOk && pmuIsRtos) {
        uint64_t pOut[4] = {};
        IOReturn pr = pmu580Boot(pOut, true);
        if (pr == kIOReturnSuccess) {
            const char *wErr = pmu580AcrInitWpr();
            strK(P, "pmu-boot", wErr ? wErr : "ok");
            gotMsg = (wErr == nullptr);
        } else {
            strK(P, "pmu-boot", "pmu580Boot failed");
        }
    } else if (!fail && halted && mbox0 == 0 && wprOk) {
        wr32(NV_SEC2 + 0x014, 0xffffffff);
        uint32_t c = rd32(NV_SEC2 + 0x100);
        if (c & (1u << 6)) wr32(NV_SEC2 + 0x130, 0x2); else wr32(NV_SEC2 + 0x100, 0x2);
        for (uint32_t t = 0; t < 10000 && !gotMsg; t++) {
            if (rd32(NV_SEC2 + 0xa30) != rd32(NV_SEC2 + 0xa34)) gotMsg = true; else IODelay(100);
        }
        uint32_t head = rd32(NV_SEC2 + 0xa30), tail = rd32(NV_SEC2 + 0xa34);
        putK(P, "sec2-cpuctl", rd32(NV_SEC2 + 0x100));
        putK(P, "msgq-head", head); putK(P, "msgq-tail", tail);
        putK(P, "sec2-mbox0", rd32(NV_SEC2 + 0x040));
        if (gotMsg) {
            uint32_t w[16];
            if (tail >= kSec2Emem) {   // gp102_flcn_pio_emem_rd
                wr32(NV_SEC2 + 0xac0, (1u << 25) | (tail - kSec2Emem));
                for (uint32_t i = 0; i < 16; i++) w[i] = rd32(NV_SEC2 + 0xac4);
            } else {
                wr32(NV_SEC2 + 0x1c0, (1u << 25) | tail);
                for (uint32_t i = 0; i < 16; i++) w[i] = rd32(NV_SEC2 + 0x1c4);
            }
            char raw[16 * 9 + 1]; uint32_t pos = 0;
            for (uint32_t i = 0; i < 16; i++) pos += (uint32_t)snprintf(raw + pos, sizeof raw - pos, "%s%08x", i ? " " : "", w[i]);
            strK(P, "initmsg-raw", raw);
            // nvfw_falcon_msg (unit_id, size, ctrl_flags, seq_id) + nvfw_sec2_msg_init
            char dec[200];
            snprintf(dec, sizeof dec, "unit 0x%02x size %u msg_type %u num_queues %u | q0 off 0x%08x size %u idx %u id %u"
                     " | q1 off 0x%08x size %u idx %u id %u", w[0] & 0xff, (w[0] >> 8) & 0xff, w[1] & 0xff, (w[1] >> 8) & 0xff,
                     w[2], w[3] & 0xffff, (w[3] >> 16) & 0xff, w[3] >> 24, w[4], w[5] & 0xffff, (w[5] >> 16) & 0xff, w[5] >> 24);
            strK(P, "initmsg", dec);
        }
    }
    putK(P, "pmc", rd32(NV_PMC_ENABLE));
    const char *r = fail ? fail :
                    !halted ? "ACR: falcon non fermato" :
                    mbox0 != 0 ? "ACR: mailbox errata" :
                    !wprOk ? "WPR non configurata" :
                    !gotMsg ? "SEC2 senza messaggio" : "ACR eseguito, SEC2 avviato";
    strK(P, "result", r);
    PSLOG("ACR: %s (%u ms, mbox 0x%08x 0x%08x, WPR 0x%08x-0x%08x)", r, ms, mbox0, mbox1, ws, wl);
    if (fecs) {
        bool up = fecsTest(!fail && halted && mbox0 == 0 && wprOk && gotMsg);
        bool gold = false;
        if (golden && up) gold = goldenTest();
        else if (golden) strK("golden", "result", "non eseguito (FECS)");
        if (grch && gold) grchTest(cp);
        else if (grch) strK("grch", "result", "non eseguito (golden)");
        if (cp && !gold) strK(fMt ? "mt" : "cp", "result", "non eseguito (golden o FECS)");
    }
    // 0.31.0 (ANALISI_43): ACR-1 = prova a vuoto del bootstrap del PMU (falcon id 0). Nessun GR, nessun clock.
    // Esito in PS-pmu-* : "boot-msg" (le 4 parole di risposta) decide. Un "errore di firma" = la via meccanica è aperta.
    if (pmuDry) {
        const char *P2 = "pmu";
        bool acrOk = !fail && halted && mbox0 == 0 && wprOk && gotMsg;
        if (!acrOk) { strK(P2, "result", "non eseguito (ACR)"); }
        else {
            wr32(NV_SEC2 + 0xa34, rd32(NV_SEC2 + 0xa30));   // consuma il messaggio init di SEC2 (come fecsTest)
            wr32(NV_SEC2 + 0x004, 0x40);
            const char *e = sec2Bootstrap(0, "boot", P2);   // scrive pmu/boot-us e pmu/boot-msg
            if (e) strK(P2, "result", e);                   // es. "SEC2: errore nel bootstrap" = raggiunto il controllo firma
            else   strK(P2, "result", "PMU bootstrap: nessun errore (firma accettata?!)");
        }
    }
}

// ===== 0.19.0 (ANALISI_18): FECS e GPCCS =====
#include "gr_init_01.h"      // generato da acr/genera_grinit_01.py: kGrInit
#include "gr_sw_01.h"        // Nouveau v6.6 sw_ctx/sw_bundle_init/sw_method_init
#include "gr_mmio_01.h"      // Nouveau gp107 runtime MMIO list

const char *PascalGPU::grInitTrace() {
    // Nouveau gp107_gr_load() applies the verified sw_nonctx stream and then
    // runs gf100_gr_init()'s generation-specific callbacks.  The callbacks
    // are part of the real runtime chain; applying sw_nonctx alone is not
    // sufficient for the later firmware-backed context generator.
    wr32(0x400500, 0x00000000);
    for (const auto &e : kSwNonctx) {
        uint32_t v = e[1];
        if (e[0] == 0x4188b4) v = kFbMmuWrF >> 8;
        if (e[0] == 0x4188b8) v = kFbMmuRdF >> 8;
        wr32(e[0], v);
    }
    if (!grWaitIdle()) return "GR nonctx non torna idle";

    // gm200_gr_init_gpc_mmu()
    wr32(0x418880, rd32(0x100c80) & 0xf0001fffu);
    wr32(0x418890, 0); wr32(0x418894, 0);
    wr32(0x4188b4, rd32(0x100cc8));
    wr32(0x4188b8, rd32(0x100ccc));
    wr32(0x4188b0, rd32(0x100cc4));

    // gk104_gr_init_vsc_stream_master()
    wr32(0x503018, 1);

    // gf117_gr_init_zcull(): tpc_total=5 (2+3 MX350) or 6 (3+3 GTX 1050 3GB;
    // tile [0,1,0,1,0,1], primes->5, magic=ceil(0x800000/6)=0x155556).
    if (fGtx1050) {
        wr32(0x418980, 0x00221100);
        wr32(0x503914, 0x00000503); wr32(0x503910, 0x00040006); wr32(0x503918, 0x00155556);
        wr32(0x50b914, 0x00000503); wr32(0x50b910, 0x00040006); wr32(0x50b918, 0x00155556);
        wr32(0x41bfd4, 0x00155556);
    } else {
        wr32(0x418980, 0x00012100);
        wr32(0x503914, 0x00000102); wr32(0x503910, 0x00040005); wr32(0x503918, 0x0019999a);
        wr32(0x50b914, 0x00000103); wr32(0x50b910, 0x00040005); wr32(0x50b918, 0x0019999a);
        wr32(0x41bfd4, 0x0019999a); // GPC_BCAST(0x3fd4) (was typo 0x4183d4 -> badf5040)
    }

    // gm200_gr_init_num_active_ltcs() and gp100_gr_init_rop_active_fbps().
    wr32(0x4188ac, rd32(0x100800)); wr32(0x41833c, rd32(0x100804));
    const uint32_t fbp = rd32(0x12006c) & 0xf;
    mask32(0x408850, 0xf, fbp); mask32(0x408958, 0xf, fbp);

    // gp102_gr_init_swdx_pes_mask().
    const uint32_t pes = (rd32(0x500c50) & 0xf) | ((rd32(0x508c50) & 0xf) << 4);
    wr32(0x4181d0, pes);

    // The remainder mirrors gf100_gr_init() for the GP107 descriptor.
    wr32(0x400500, 0x00010001);
    wr32(0x400100, 0xffffffff); wr32(0x40013c, 0xffffffff); wr32(0x400124, 2);
    wr32(0x409c24, 0x000e0002);
    wr32(0x407020, 0x40000000);
    wr32(0x405848, 0xc0000000); mask32(0x40584c, 1, 1);
    mask32(0x419cc0, 8, 8);
    wr32(0x404000, 0xc0000000); wr32(0x404600, 0xc0000000); wr32(0x408030, 0xc0000000);
    wr32(0x406018, 0xc0000000); wr32(0x404490, 0xc0000000);
    wr32(0x405840, 0xc0000000); wr32(0x405844, 0x00ffffff);
    for (uint32_t g = 0; g < 2; g++) {
        const uint32_t gb = 0x500000 + g * 0x8000;
        const uint32_t pb = 0x503000 + g * 0x8000;
        wr32(gb + 0x420, 0xc0000000); wr32(gb + 0x900, 0xc0000000);
        wr32(gb + 0x1028, 0xc0000000); wr32(gb + 0x824, 0xc0000000);
        const uint32_t nt = fTpcNr[g];
        for (uint32_t t = 0; t < nt; t++) {
            const uint32_t tu = 0x504000 + g * 0x8000 + t * 0x800;
            wr32(tu + 0x508, 0xffffffff); wr32(tu + 0x50c, 0xffffffff);
            wr32(tu + 0x224, 0xc0000000); wr32(tu + 0x430, 0xc0000000);
            wr32(tu + 0x644, 0x00dffffe); wr32(tu + 0x64c, 0x00000105);
            wr32(tu + 0x084, 0xc0000000); wr32(tu + 0x48c, 0xc0000000);
        }
        wr32(gb + 0x2c90, 0xffffffff); wr32(gb + 0x2c94, 0xffffffff);
        wr32(pb + 0x038, 0xc0000000);
    }
    const uint32_t ropCount = rd32(0x12006c) & 0xff;
    for (uint32_t r = 0; r < ropCount && r < 32; r++) {
        const uint32_t ro = 0x410000 + r * 0x400;
        wr32(ro + 0x144, 0x40000000); wr32(ro + 0x070, 0x40000000);
        wr32(ro + 0x204, 0xffffffff); wr32(ro + 0x208, 0xffffffff);
    }
    wr32(0x400108, 0xffffffff); wr32(0x400138, 0xffffffff);
    wr32(0x400118, 0xffffffff); wr32(0x400130, 0xffffffff);
    wr32(0x40011c, 0xffffffff); wr32(0x400134, 0xffffffff);
    wr32(0x400054, 0x2c350f63);
    if (!grWaitIdle()) return "GR init callback non torna idle";
    return nullptr;
}

// gp102_sec2_acr_bootstrap_falcon sulla coda 0 (0x01000000, 128 byte); risposta sulla coda messaggi (0x01000080, 128 byte)
const char *PascalGPU::sec2Bootstrap(uint32_t id, const char *name, const char *domain) {
    const char *P = domain;
    char key[48];
    uint32_t head = rd32(NV_SEC2 + 0xa00), tail = rd32(NV_SEC2 + 0xa04);
    if (head != tail || head < kSec2Emem || head + 0x10 > kSec2Emem + 0x80 || (head & 3)) return "coda comandi in stato inatteso";
    uint32_t mt = rd32(NV_SEC2 + 0xa34);
    if (rd32(NV_SEC2 + 0xa30) != mt || mt < kSec2Emem + 0x80 || mt + 0x10 > kSec2Emem + 0x100) return "coda messaggi in stato inatteso";
    wr32(NV_SEC2 + 0xac0, (1u << 24) | (head - kSec2Emem));
    wr32(NV_SEC2 + 0xac4, 0x00031008);                      // unità ACR, 16 byte, STATUS | INTR, sequenza 0
    wr32(NV_SEC2 + 0xac4, 0);                               // BOOTSTRAP_FALCON
    wr32(NV_SEC2 + 0xac4, 0);                               // RESET_YES
    wr32(NV_SEC2 + 0xac4, id);
    wr32(NV_SEC2 + 0xa00, head + 0x10);
    uint64_t t0 = nowNs();
    bool got = false;
    for (uint32_t t = 0; t < 20000 && !got; t++) {
        got = rd32(NV_SEC2 + 0xa30) != mt;
        if (!got) IODelay(100);
    }
    snprintf(key, sizeof key, "%s-us", name); putK(P, key, (uint32_t)((nowNs() - t0) / 1000));
    if (!got) return "SEC2 non risponde al comando";
    // 0.46.35: lettura estesa (16 word) e decodifica tollerante.  Il SEC2
    // 580.196 al bootstrap legacy risponde con un messaggio corto da 8 byte
    // (hdr 0x00000808, payload 0x00006100) invece del formato v1 da 16 byte
    // (0x1008 + msg_type + error_code + falcon_id).  Accettiamo anche quello
    // e registriamo tutto; lo stadio "avvio" dira' se i falcon sono partiti.
    uint32_t w[16];
    wr32(NV_SEC2 + 0xac0, (1u << 25) | (mt - kSec2Emem));
    for (uint32_t i = 0; i < 16; i++) w[i] = rd32(NV_SEC2 + 0xac4);
    char raw[16 * 9 + 1]; uint32_t pos = 0;
    for (uint32_t i = 0; i < 16; i++)
        pos += (uint32_t)snprintf(raw + pos, sizeof raw - pos, "%s%08x", i ? " " : "", w[i]);
    snprintf(key, sizeof key, "%s-msg", name); strK(P, key, raw);
    // il consumo segue hdr.size (8 byte nel formato corto, 16 nel v1)
    uint32_t rsz = w[0] & 0xff00u; rsz >>= 8; rsz &= 0xffu;
    if (rsz < 8 || rsz > 0x40) rsz = 0x10;
    wr32(NV_SEC2 + 0xa34, mt + rsz);
    wr32(NV_SEC2 + 0x004, 0x40);
    {   // stato delle due code dopo la risposta (tail comandata dal firmware)
        char qs[96];
        snprintf(qs, sizeof qs, "a00 %08x a04 %08x a30 %08x a34 %08x rsz %u",
                 rd32(NV_SEC2 + 0xa00), rd32(NV_SEC2 + 0xa04), rd32(NV_SEC2 + 0xa30), rd32(NV_SEC2 + 0xa34), rsz);
        snprintf(key, sizeof key, "%s-q", name); strK(P, key, qs);
    }
    const bool v1 = (w[0] & 0xffff) == 0x1008 && (w[1] & 0xff) == 0;
    const bool short8 = (w[0] & 0xffff) == 0x0808 && (w[1] & 0xff) == 0;
    if (bootFlag("-pga_sec2strict") ? !v1 : !(v1 || short8)) return "messaggio di SEC2 inatteso";
    if (v1) {
        if (w[2] != 0) return "SEC2: errore nel bootstrap";
        if (w[3] != id) return "SEC2: falcon diverso nella risposta";
        return nullptr;
    }
    // formato corto: w1 = 0x00006100 -> byte basso 0 (msg_type 0 = risposta
    // BOOTSTRAP_FALCON), 0x61 negli 8 bit alti (possibile stato/errore).
    snprintf(key, sizeof key, "%s-short", name);
    snprintf(raw, sizeof raw, "id=%u code=0x%x w2=0x%x w3=0x%x", id, (w[1] >> 8) & 0xffffff, w[2], w[3]);
    strK(P, key, raw);
    return nullptr;
}

// 0.46.36: variante V1 del bootstrap ACR (unita' 7, comando 24 byte, risposta
// 20 byte: hdr 0x1407, msg_type, error_code, falcon_id, unkn08).  Il SEC2
// 580.196 sul canale legacy (unita' 8) risponde con il messaggio corto
// 0x0808/0x6100; proviamo il protocollo moderno per capire se il firmware lo
// implementa, e in tal caso i falcon partono davvero.
const char *PascalGPU::sec2BootstrapV1(uint32_t id, const char *name, const char *domain) {
    const char *P = domain;
    char key[48];
    uint32_t head = rd32(NV_SEC2 + 0xa00), tail = rd32(NV_SEC2 + 0xa04);
    if (head != tail || head < kSec2Emem || head + 0x18 > kSec2Emem + 0x80 || (head & 3)) return "coda comandi V1 in stato inatteso";
    uint32_t mt = rd32(NV_SEC2 + 0xa34);
    if (rd32(NV_SEC2 + 0xa30) != mt || mt < kSec2Emem + 0x80 || mt + 0x14 > kSec2Emem + 0x100) return "coda messaggi V1 in stato inatteso";
    wr32(NV_SEC2 + 0xac0, (1u << 24) | (head - kSec2Emem));
    wr32(NV_SEC2 + 0xac4, 0x00031807);                      // unita' ACR V1 (7), 24 byte, STATUS | INTR, seq 0
    wr32(NV_SEC2 + 0xac4, 0);                               // cmd_type BOOTSTRAP_FALCON + 3 pad
    wr32(NV_SEC2 + 0xac4, 0);                               // flags RESET_YES
    wr32(NV_SEC2 + 0xac4, id);                              // falcon_id
    wr32(NV_SEC2 + 0xac4, 0);                               // unkn08
    wr32(NV_SEC2 + 0xac4, 0);                               // unkn0c
    wr32(NV_SEC2 + 0xa00, head + 0x18);
    uint64_t t0 = nowNs();
    bool got = false;
    for (uint32_t t = 0; t < 20000 && !got; t++) {
        got = rd32(NV_SEC2 + 0xa30) != mt;
        if (!got) IODelay(100);
    }
    snprintf(key, sizeof key, "%s-v1us", name); putK(P, key, (uint32_t)((nowNs() - t0) / 1000));
    if (!got) return "SEC2 non risponde al comando V1";
    uint32_t w[16];
    wr32(NV_SEC2 + 0xac0, (1u << 25) | (mt - kSec2Emem));
    for (uint32_t i = 0; i < 16; i++) w[i] = rd32(NV_SEC2 + 0xac4);
    char raw[16 * 9 + 1]; uint32_t pos = 0;
    for (uint32_t i = 0; i < 16; i++)
        pos += (uint32_t)snprintf(raw + pos, sizeof raw - pos, "%s%08x", i ? " " : "", w[i]);
    snprintf(key, sizeof key, "%s-v1msg", name); strK(P, key, raw);
    uint32_t rsz = (w[0] >> 8) & 0xffu;
    if (rsz < 8 || rsz > 0x40) rsz = 0x14;
    wr32(NV_SEC2 + 0xa34, mt + rsz);
    wr32(NV_SEC2 + 0x004, 0x40);
    {
        char qs[96];
        snprintf(qs, sizeof qs, "a00 %08x a04 %08x a30 %08x a34 %08x rsz %u",
                 rd32(NV_SEC2 + 0xa00), rd32(NV_SEC2 + 0xa04), rd32(NV_SEC2 + 0xa30), rd32(NV_SEC2 + 0xa34), rsz);
        snprintf(key, sizeof key, "%s-v1q", name); strK(P, key, qs);
    }
    if ((w[0] & 0xffff) != 0x1407 || (w[1] & 0xff) != 0) return "risposta V1 inattesa";
    if (w[2] != 0) return "V1: errore nel bootstrap";
    if (w[3] != id) return "V1: falcon diverso nella risposta";
    return nullptr;
}

uint32_t PascalGPU::fecsAsk(uint32_t data, uint32_t mthd, uint32_t timeoutUs) {
    wr32(0x409800, 0); wr32(0x409500, data); wr32(0x409504, mthd);
    if (!timeoutUs) return 0;
    for (uint32_t t = 0; t < timeoutUs; t += 10) {
        uint32_t v = rd32(0x409800);
        if (v) return v;
        IODelay(10);
    }
    return 0;
}

bool PascalGPU::fecsTest(bool acrOk) {
    const char *P = "fecs", *fail = nullptr, *stage = "ACR";
    uint32_t sCtx = 0, sZcull = 0, sPm = 0;
    if (!acrOk) fail = "ACR non riuscito";
    if (!fail && !fPmu580Ready) {                           // il messaggio di init va consumato solo in modo SEC2 legacy
        stage = "coda";
        wr32(NV_SEC2 + 0xa34, rd32(NV_SEC2 + 0xa30));
        wr32(NV_SEC2 + 0x004, 0x40);
    }
    if (!fail) {                                            // reset di GR via PMC
        stage = "reset GR";
        mask32(NV_PMC_ENABLE, kGrPmc, 0); (void)rd32(NV_PMC_ENABLE); IODelay(20);
        mask32(NV_PMC_ENABLE, kGrPmc, kGrPmc);
        putK(P, "pmc", rd32(NV_PMC_ENABLE));
        IODelay(100);
        char t[80];
        snprintf(t, sizeof t, "409604 %08x 502608 %08x 50a608 %08x", rd32(0x409604), rd32(0x502608), rd32(0x50a608));
        strK(P, "gr-topologia", t);
        // MX350: gpc_nr is low 5 bits; ROP count at bits 20:16 is 1 on the
        // 64-bit memory bus versus 2 on the reference card. Accept both.
        {
            const uint32_t topo = rd32(0x409604);
            const uint32_t gpcNr = topo & 0x1f;
            const uint32_t t0 = rd32(0x502608) & 0xff, t1 = rd32(0x50a608) & 0xff;
            putK(P, "gpc-nr", gpcNr); putK(P, "rop-nr", (topo >> 16) & 0x1f);
            putK(P, "tpc-nr0", t0); putK(P, "tpc-nr1", t1);
            if (fGtx1050) {
                if (gpcNr != 2 || t0 + t1 != 6 || t0 == 0 || t1 == 0) fail = "topologia GR inattesa per GTX 1050 3GB (attesi 2 GPC, 6 TPC)";
                else { fTpcNr[0] = (uint8_t)t0; fTpcNr[1] = (uint8_t)t1; }
            } else if (gpcNr != 2 || t0 != 2 || t1 != 3) fail = "topologia GR inattesa per MX350";
        }
    }
    if (!fail) { stage = "init GR"; fail = grInitTrace(); putK(P, "400700", rd32(0x400700)); }
    if (!fail && fPmu580Ready) {
        stage = "bootstrap GR via PMU580";
        fail = pmu580AcrBootstrapGr();
    } else {
        // 0.46.37: l'unita' V1 (7) non risponde su 580.196: solo legacy (8), come 0.46.35
        if (!fail) { stage = "bootstrap FECS"; fail = sec2Bootstrap(2, "fecs-boot"); }
        if (!fail) { stage = "bootstrap GPCCS"; fail = sec2Bootstrap(3, "gpccs-boot"); }
        strK(P, "acr-proto", "legacy unita 8");
    }
    if (fAcrShadowBase && !fPmu580Ready) {                  // 0.46.36: stato WPR dopo il bootstrap (solo modo SEC2 legacy)
        char ws[96]; int wp = 0;
        for (uint32_t i = 0; i < 4; i++)
            wp += snprintf(ws + wp, sizeof ws - wp, "%s%x:%x", i ? " " : "",
                           sR(fAcrShadowBase + i * 24), sR(fAcrShadowBase + i * 24 + 20));
        strK(P, "wpr-stato", ws);
        // 0.46.37: SEC2 ha copiato l'immagine FECS da ombra a WPR?
        uint32_t lsb2 = sR(fAcrShadowBase + 24 + 4);
        uint32_t img2 = sR(fAcrShadowBase + lsb2 + 192);
        char cs[128];
        snprintf(cs, sizeof cs, "hdr wpr %08x ombra %08x | img@%x wpr %08x ombra %08x",
                 sR(fAcrWprBase), sR(fAcrShadowBase), img2, sR(fAcrWprBase + img2), sR(fAcrShadowBase + img2));
        strK(P, "wpr-copia", cs);
        // 0.46.37: il payload corto 0x6100 e' un offset EMEM? dump di 16 word a 0x6100
        char es[16 * 9 + 1]; uint32_t ep = 0;
        wr32(NV_SEC2 + 0xac0, (1u << 25) | 0x6100);
        for (uint32_t i = 0; i < 16; i++)
            ep += (uint32_t)snprintf(es + ep, sizeof es - ep, "%s%08x", i ? " " : "", rd32(NV_SEC2 + 0xac4));
        strK(P, "emem-6100", es);
    }
    if (!fail && !fPmu580Ready) { (void)sec2Bootstrap(9, "bad-boot"); }      // 0.46.37: sonda solo modo SEC2 legacy
    if (!fail) {
        stage = "avvio";
        wr32(0x409800, 0); wr32(0x41a10c, 0); wr32(0x40910c, 0);
        uint32_t g = rd32(0x41a100), f = rd32(0x409100);
        putK(P, "gpccs-cpuctl", g); putK(P, "fecs-cpuctl", f);
        // 0.46.35: stato dei falcon e delle code SEC2 dopo i due bootstrap
        putK(P, "fecs-mbox0", rd32(0x409040)); putK(P, "fecs-mbox1", rd32(0x409044));
        putK(P, "gpccs-mbox0", rd32(0x41a040)); putK(P, "gpccs-mbox1", rd32(0x41a044));
        putK(P, "sec2-a04", rd32(NV_SEC2 + 0xa04)); putK(P, "sec2-a34", rd32(NV_SEC2 + 0xa34));
        putK(P, "sec2-a30", rd32(NV_SEC2 + 0xa30));
        if (g & 0x10) wr32((g & 0x40) ? 0x41a130 : 0x41a100, 2);  // 0.46.36: avvia solo se fermo (bit4)
        if (f & 0x10) wr32((f & 0x40) ? 0x409130 : 0x409100, 2);
        bool up = false;
        for (uint32_t t = 0; t < 20000 && !up; t++) { up = rd32(0x409800) & 1; if (!up) IODelay(100); }
        putK(P, "409800", rd32(0x409800));
        putK(P, "fecs-cpuctl-dopo", rd32(0x409100)); putK(P, "gpccs-cpuctl-dopo", rd32(0x41a100));
        putK(P, "fecs-mbox0-dopo", rd32(0x409040)); putK(P, "gpccs-mbox0-dopo", rd32(0x41a040));
        if (!up) fail = "FECS non pronto";
    }
    if (!fail) {
        stage = "domande";
        (void)fecsAsk(0x7fffffff, 0x21, 0);
        sCtx = fecsAsk(0, 0x10, 2000000);
        sZcull = fecsAsk(0, 0x16, 2000000);
        sPm = fecsAsk(0, 0x25, 2000000);
        putK(P, "size-ctx", sCtx); putK(P, "size-zcull", sZcull); putK(P, "size-pm", sPm);
        if (!sCtx || !sZcull || !sPm) fail = "FECS non risponde";
    }
    // CTX/ZCULL match GP107; PM size is 0x1800 on MX350's one-ROP/64-bit FBPA config.
    // 6-SM GP107 can report larger CTX/ZCULL/PM values: record and accept the
    // hardware-reported sizes for 1c91, bounded by the enlarged context arena.
    bool same;
    if (fGtx1050) {
        same = !fail && sCtx > 0 && sZcull > 0 && sPm > 0 && sCtx <= kGrCtxMax && sZcull <= 0x100000u && sPm <= 0x10000u;
        if (same) { fGrCtxSize = sCtx; fGrZcullSize = sZcull; fGrPmSize = sPm; }
    } else {
        same = sCtx == 0x62400 && sZcull == 0x50400 && (sPm == 0x1d00 || sPm == 0x1800);
        if (same) { fGrCtxSize = sCtx; fGrZcullSize = sZcull; fGrPmSize = sPm; }
    }
    strK(P, "same-as-nouveau", same ? "Yes" : "No");
    strK(P, "stage", stage);
    const char *r = fail ? fail : same ? "FECS e GPCCS avviati" : "FECS risponde, valori diversi dalla traccia";
    strK(P, "result", r);
    PSLOG("FECS: %s (%s; ctx 0x%x zcull 0x%x pm 0x%x)", r, stage, sCtx, sZcull, sPm);
    return !fail && same;
}

// ===== 0.20.0 (ANALISI_27): contesto GR golden =====
#include "gr_golden_01.h"    // generato da acr/genera_golden_01.py: kGolden, kGoldenRef
static constexpr uint32_t kGdBase = 0x03000000;             // VRAM fisica, libera da ogni altra prova
static constexpr uint32_t kGdInst = kGdBase, kGdPd3 = kGdBase + 0x1000, kGdPd2 = kGdBase + 0x2000, kGdPd1 = kGdBase + 0x3000;
static constexpr uint32_t kGdPd0 = kGdBase + 0x4000, kGdPt = kGdBase + 0x5000;   // tre tabelle da 4 KiB
static constexpr uint32_t kGdBundle = kGdBase + 0x10000, kGdPool = kGdBase + 0x20000;
static constexpr uint32_t kGdAttrib = kGdBase + 0x40000, kGdCtx = kGdBase + 0x170000;
static constexpr uint32_t kGdEnd = kGdBase + 0x260000;
static constexpr uint32_t kGdCtxVa = 0x377000, kGdReserved = 0x80000;
static const struct { uint32_t va, pa, size, flags; } kGdMap[] = {   // VA e dimensioni della traccia di nouveau
    { 0x016000, kGdBundle, 0x3000, 0x21 }, { 0x230000, kGdPool, 0x20000, 0x21 },
    { 0x250000, kGdAttrib, 0x127000, 0x21 }, { kGdCtxVa, kGdCtx, 0xf0000, 0x01 },
};

void PascalGPU::gdPtSet(uint32_t va, uint64_t pa, uint32_t flags) {
    const uint32_t chunk = (va >> 21) & 3u;
    const uint32_t idx = (va >> 12) & 0x1ffu;
    ptSet(kGdPt + chunk * 0x1000, idx, pa, flags);
}

uint64_t PascalGPU::gdPtGet(uint32_t va) const {
    const uint32_t chunk = (va >> 21) & 3u;
    const uint32_t idx = (va >> 12) & 0x1ffu;
    const uint32_t pt = kGdPt + chunk * 0x1000 + idx * 8;
    return (uint64_t)vR(pt) | ((uint64_t)vR(pt + 4) << 32);
}

bool PascalGPU::grWaitIdle() {
    for (uint32_t t = 0; t < 20000; t++) {
        (void)rd32(0x400700);
        (void)rd32(0x002640);
        if (!(rd32(0x40060c) & 1)) return true;
        IODelay(100);
    }
    return false;
}

bool PascalGPU::goldenMem() {
    if (!fBar1 || fBar1->getLength() < kGdEnd) return false;
    for (uint32_t a = kGdBase; a < kGdEnd; a += 4) vW(a, 0);
    vW(kGdPd3, gp100Pde(kGdPd2));
    vW(kGdPd2, gp100Pde(kGdPd1));
    vW(kGdPd1, gp100Pde(kGdPd0));
    for (uint32_t i = 0; i < 3; i++) vW(kGdPd0 + i * 16 + 8, gp100Pde(kGdPt + i * 0x1000));
    for (const auto &m : kGdMap)
        for (uint32_t o = 0; o < m.size; o += 0x1000) gdPtSet(m.va + o, m.pa + o, m.flags);
    vW(kGdInst + 0x200, kGdPd3 | (1u << 10) | (1u << 11));
    vW(kGdInst + 0x208, 0xffffffffu);
    vW(kGdInst + 0x20c, 0x0001ffffu);
    vW(kGdInst + 0x210, (kGdCtxVa + kGdReserved) | 4);
    vW(kGdInst + 0x214, 0);
    OSSynchronizeIO();
    if (vR(kGdInst + 0x200) != (kGdPd3 | (1u << 10) | (1u << 11)) || vR(kGdInst + 0x210) != 0x3f7004) return false;
    for (const auto &m : kGdMap)
        for (uint32_t o = 0; o < m.size; o += 0x1000)
            if (gdPtGet(m.va + o) != (((m.pa + o) >> 4) | m.flags)) return false;
    waitReg(NV_MMU_CTRL, 0x00ff0000, true, 2000);
    wr32(NV_MMU_INV_PDB, (kGdPd3 >> 12) << 4);
    wr32(NV_MMU_INV_PDB_HI, 0);
    wr32(NV_MMU_INV_TRIGGER, 0x80000001);
    return waitReg(NV_MMU_CTRL, 0x00008000, true, 2000);
}

bool PascalGPU::fecsWait(uint32_t okBit, uint32_t errBit, const char *name) {
    uint32_t v = 0; bool ok = false;
    for (uint32_t t = 0; t < 200000; t++) {
        v = rd32(0x409800);
        if (v & errBit) break;
        if (v & okBit) { ok = true; break; }
        IODelay(10);
    }
    putK("golden", name, v);
    return ok;
}

bool PascalGPU::goldenTest() {
    const char *P = "golden", *fail = nullptr, *stage = "memoria";
    uint32_t diff = 0, nonZero = 0, done = 0;
    bool head = false, bound = false;
    strK(P, "result", "in corso");
    uint64_t t0 = nowNs();
    if (!goldenMem()) fail = "memoria, tabelle o TLB";
    if (!fail) {                                            // gf100_grctx_generate: FE_PWR_MODE e reset di FECS
        stage = "reset FECS";
        wr32(0x404170, 0x12);
        bool ok = waitReg(0x404170, 0x10, false, 2000000);
        wr32(0x409614, 0x70); IODelay(10);
        mask32(0x409614, 0x700, 0x700); IODelay(10); (void)rd32(0x409614);
        wr32(0x404170, 0x10);
        ok = waitReg(0x404170, 0x10, false, 2000000) && ok;
        wr32(0x40802c, 1);
        if (!ok) fail = "0x404170 non torna pronto";
    }
    if (!fail) {
        stage = "bind (metodo 3)";
        mask32(0x409800, 0x30, 0);
        wr32(0x409500, 0x80000000u | (kGdInst >> 12));
        wr32(0x409504, 3);
        bound = fecsWait(0x10, 0x20, "409800-bind");
        if (!bound) fail = "FECS rifiuta il contesto (metodo 3)";
    }
    if (!fail) {
        stage = "scritture";
        vW(kGdCtx + 0x1c, 1); vW(kGdCtx + 0x20, 0); vW(kGdCtx + 0x28, 0); vW(kGdCtx + 0x2c, 0);
        OSSynchronizeIO(); (void)vR(kGdCtx + 0x1c);
        // This is the firmware-backed Nouveau order: sw_ctx, dynamic
        // gp107_grctx patches, sw_bundle_init ICMD, then sw_method_init.
        // The reconstructed kGolden table stays available for comparison but
        // is not substituted for these verified upstream streams.
        // gf100_grctx_generate_main disables the MC context gate and the GR
        // idle watchdog while it builds the image; restore both even on a
        // failed stream so the subsequent FECS save remains fail-closed.
        const uint32_t idleTimeout = rd32(0x404154);
        wr32(0x000260, 0);
        for (const auto &e : kSwCtx) {
            uint32_t v = e[1];
            if (e[0] == 0x4188b4) v = kFbMmuWrF >> 8;
            if (e[0] == 0x4188b8) v = kFbMmuRdF >> 8;
            wr32(e[0], v); done++;
        }
        // gf100_grctx_generate_main waits for the firmware-backed sw_ctx
        // stream to settle before changing the watchdog or applying the
        // per-channel callback patches.
        if (!grWaitIdle()) fail = "GR occupato dopo sw_ctx";
        wr32(0x404154, 0);
        for (const auto &e : kGrMmio) { wr32(e[0], grMmioVal(e[0], e[1])); done++; }
        // GP107 callback tails omitted from the compact generated list:
        // gm107_grctx_generate_pagepool() and gm107_grctx_generate_attrib_cb().
        wr32(0x418e30, 0x80000000); done++;
        // Callback receives the channel VA (0x250000), while kGdAttrib is
        // only the BAR1 physical backing page.
        wr32(0x419c2c, 0x10000000 | (0x250000 >> 12)); done++;
        // gp107_grctx_generate_unkn() (read-modify-write, not a guessed
        // replay) and the topology-dependent floorsweep used by Nouveau.
        mask32(0x418c6c, 0x00000001, 0x00000001);
        mask32(0x41980c, 0x00000010, 0x00000010);
        mask32(0x41be08, 0x00000004, 0x00000004);
        mask32(0x4064c0, 0x80000000, 0x80000000);
        mask32(0x405800, 0x08000000, 0x08000000);
        mask32(0x419c00, 0x00000008, 0x00000008);
        const uint32_t gpcBase[2] = { 0x500000, 0x508000 };
        const uint32_t tpcCount[2] = { fTpcNr[0], fTpcNr[1] };
        const uint32_t tpcTotal = tpcCount[0] + tpcCount[1];
        const uint32_t ppcTpcMask[2] = { rd32(gpcBase[0] + 0xc30), rd32(gpcBase[1] + 0xc30) };
        uint32_t sm = 0;
        for (uint32_t t = 0; t < 3; t++) for (uint32_t g = 0; g < 2; g++) if (t < tpcCount[g]) { sm++;
            const uint32_t u = 0x504000 + g * 0x8000 + t * 0x800;
            // gp107 uses gm107_grctx_generate_sm_id: three writes, no
            // gf100-era 0x4e8 register.
            wr32(u + 0x698, sm - 1); wr32(gpcBase[g] + 0xc10 + t * 4, sm - 1); wr32(u + 0x088, sm - 1);
        }
        putK(P, "sm-count", sm);
        putK(P, "gpc-count", 2); putK(P, "tpc-count", tpcTotal);
        wr32(0x405870, fGtx1050 ? 0x33u : 0x23u); wr32(0x406028, fGtx1050 ? 0x33u : 0x23u);
        // Exact gf100_gr_oneinit_tiles + gf117_grctx_generate_rop_mapping,
        // generalized to the live 2-GPC {fTpcNr[0], fTpcNr[1]} topology.
        uint8_t tile[32] = {}, gpcMap[2] = { 0, 1 };
        if (tpcCount[gpcMap[1]] > tpcCount[gpcMap[0]]) { uint8_t sw = gpcMap[0]; gpcMap[0] = gpcMap[1]; gpcMap[1] = sw; }
        const uint32_t tpcMax = tpcCount[gpcMap[0]];
        const uint32_t mulFactor = ((2u * tpcMax) & 1u) ? 2u : 1u;
        const uint32_t denom = 2u * tpcMax * mulFactor;
        uint32_t initFrac[2]; int32_t runErr[2];
        for (uint32_t j = 0; j < 2; j++) {
            initFrac[j] = tpcCount[gpcMap[j]] * 2u * mulFactor;
            runErr[j] = (int32_t)initFrac[j] + (int32_t)(j * tpcMax * mulFactor) - (int32_t)(denom / 2u);
        }
        uint32_t ti = 0;
        while (ti < tpcTotal) for (uint32_t g = 0; g < 2 && ti < tpcTotal; g++) {
            if (runErr[g] * 2 >= (int32_t)denom) { tile[ti++] = gpcMap[g]; runErr[g] += (int32_t)initFrac[g] - (int32_t)denom; }
            else runErr[g] += (int32_t)initFrac[g];
        }
        uint32_t rop[6] = {};
        for (uint32_t i = 0; i < 32; i++) rop[i / 6] |= (tile[i] & 7u) << ((i % 6) * 5);
        uint32_t ntpcv = tpcTotal, shift = 0; while (!(ntpcv & (1u << 4))) { ntpcv <<= 1; shift++; }
        uint32_t ropMagic0 = (ntpcv << 16) | (shift << 21) | (((1u << 5) % ntpcv) << 24);
        uint32_t ropMagic1 = 0; for (uint32_t i = 1; i < 7; i++) ropMagic1 |= ((1u << (i + 5)) % ntpcv) << ((i - 1) * 5);
        const uint32_t screenTile = (tpcTotal == 5) ? 1u : 5u;   // primes: 5->1, 6->5
        const uint32_t ropBase = (tpcTotal << 8) | screenTile;
        wr32(0x418bb8, ropBase); for (uint32_t i = 0; i < 6; i++) wr32(0x418b08 + i * 4, rop[i]);
        wr32(0x41bfd0, ropBase | ropMagic0); wr32(0x41bfe4, ropMagic1); for (uint32_t i = 0; i < 6; i++) wr32(0x41bf00 + i * 4, rop[i]);
        wr32(0x4078bc, ropBase); for (uint32_t i = 0; i < 6; i++) wr32(0x40780c + i * 4, rop[i]);
        uint32_t ppcMin = 0xffffffffu;
        for (uint32_t g = 0; g < 2; g++) {
            const uint32_t n = (uint32_t)__builtin_popcount(ppcTpcMask[g]);
            if (n && n < ppcMin) ppcMin = n;
        }
        if (ppcMin == 0xffffffffu) ppcMin = 1;
        uint32_t skip[8] = {};
        for (uint32_t g = 0; g < 2; g++) {
            uint32_t n = (uint32_t)__builtin_popcount(ppcTpcMask[g]), m = ppcTpcMask[g], orig = m;
            while (n-- > ppcMin) m &= m - 1;
            skip[g] = m ^ orig;
        }
        for (uint32_t i = 0; i < 8; i++) wr32(0x4064d0 + i * 4, skip[i]);
        wr32(0x406500, 0); wr32(0x405b00, (tpcTotal << 8) | 2u);
        if (fGtx1050) {                       // 3+3 TPC: GPC0 mask 0x7 | GPC1 mask 0x7<<3 = 0x38
            wr32(0x4041c4, 0x3f);
            // gp100_grctx_generate_smid_config with tpc-outer/gpc-inner SM ids:
            // sm0=(g0,t0) sm1=(g1,t0) sm2=(g0,t1) sm3=(g1,t1) sm4=(g0,t2) sm5=(g1,t2)
            wr32(0x405b60, 0x11011000); wr32(0x405b64, 0x00001202);
            wr32(0x405ba0, 0x00040200); wr32(0x405ba4, 0x00050301);
        } else {
            wr32(0x4041c4, 0x1f);
            wr32(0x405b60, 0x10020100); wr32(0x405b64, 0x11); wr32(0x405ba0, 0x00020100); wr32(0x405ba4, 0x403);
        }
        // GP107's Nouveau descriptor does not install alpha_beta_tables.
        // Do not add the GF100/GK104 fallback here: it is not part of the
        // upstream GP107 execution chain and can leave an invalid context
        // before the first GO_IDLE bundle.
        if (!grWaitIdle()) { fail = "GR occupato dopo gp107_grctx floorsweep"; }
        putK(P, "pre-bundle-400700", rd32(0x400700));
        putK(P, "pre-bundle-40060c", rd32(0x40060c));
        putK(P, "pre-bundle-2640", rd32(0x002640));
        putK(P, "pre-bundle-200", rd32(0x000200));
        putK(P, "pre-bundle-260", rd32(0x000260));
        if (fail) { putK(P, "ops-done", done); putK(P, "ops-total", done); }
        if (!fail) {
            wr32(0x400208, 0x80000000);
            uint32_t last = 0xffffffffu;
            for (const auto &e : kSwBundleInit) {
                if (e[1] != last) { wr32(0x400204, e[1]); last = e[1]; }
                wr32(0x400200, e[0]); done++;
                if ((e[0] & 0xffffu) == 0xe100u) {
                    if (!grWaitIdle()) {
                        char bd[96];
                        snprintf(bd, sizeof bd, "%08x/%08x idx %u", e[0], e[1], done);
                        strK(P, "bundle-failure", bd);
                        putK(P, "bundle-400700", rd32(0x400700));
                        putK(P, "bundle-40060c", rd32(0x40060c));
                        putK(P, "bundle-2640", rd32(0x002640));
                        putK(P, "bundle-200", rd32(0x000200));
                        fail = "GR occupato durante sw_bundle_init"; break;
                    }
                } else if (!waitReg(0x400700, 0x4, false, 2000000)) {
                    fail = "sw_bundle_init non finito (0x400700)"; break;
                }
            }
            wr32(0x400208, 0);
            if (!fail) {
                uint32_t lastClass = 0xffffffffu, lastData = 0xffffffffu;
                for (const auto &e : kSwMethodInit) {
                    const uint32_t cls = e[0] & 0xffffu;
                    const uint32_t method = (e[0] & 0xffff0000u) >> 14;
                    if (cls != lastClass) { lastClass = cls; lastData = 0xffffffffu; }
                    if (e[1] != lastData) { wr32(0x40448c, e[1]); lastData = e[1]; }
                    wr32(0x404488, 0x80000000u | cls | (method << 14)); done++;
                }
            }
        }
        // Nouveau's final GP107 callback is gm200_grctx_generate_r419a3c.
        if (!fail) mask32(0x419a3c, 0x00000014, 0);
        wr32(0x404154, idleTimeout);
        wr32(0x000260, 1);
        putK(P, "sw-ctx-ops", (uint32_t)(sizeof kSwCtx / sizeof kSwCtx[0]));
        putK(P, "sw-mmio-ops", (uint32_t)(sizeof kGrMmio / sizeof kGrMmio[0]));
        putK(P, "sw-bundle-ops", (uint32_t)(sizeof kSwBundleInit / sizeof kSwBundleInit[0]));
        putK(P, "sw-method-ops", (uint32_t)(sizeof kSwMethodInit / sizeof kSwMethodInit[0]));
        putK(P, "ops-done", done);
        putK(P, "ops-total", done);
    }
    if (!fail) {
        stage = "salvataggio (metodo 9)";
        mask32(0x409800, 0x3, 0);
        wr32(0x409500, 0x80000000u | (kGdInst >> 12));
        wr32(0x409504, 9);
        if (!fecsWait(0x1, 0x2, "409800-save")) fail = "FECS non salva il contesto (metodo 9)";
        else {
            putK(P, "409b00", rd32(0x409b00));
            mask32(0x409b00, 0x80000000, 0);
        }
    }
    {
        char d[160];
        snprintf(d, sizeof d, "400100 %08x 400108 %08x 409c18 %08x 400700 %08x 40060c %08x 002640 %08x 00259c %08x",
                 rd32(0x400100), rd32(0x400108), rd32(0x409c18), rd32(0x400700), rd32(0x40060c), rd32(0x002640), rd32(0x00259c));
        strK(P, "gr-state", d);
        snprintf(d, sizeof d, "2800 %08x %08x %08x %08x", rd32(0x2800), rd32(0x2804), rd32(0x2808), rd32(0x280c));
        strK(P, "mmu-gr", d);
    }
    if (!fail) {
        stage = "confronto";
        Sha256 sh; uint8_t h[32]; char hex[65], list[2][20 * 25 + 8]; uint32_t lp[2] = { 0, 0 }, k = 0, w0[14] = {};
        list[0][0] = list[1][0] = 0;
        sha256Init(&sh);
        for (uint32_t i = 0; i < kGoldenRefWords; i++) {
            uint32_t v = vR(kGdCtx + kGdReserved + i * 4);
            uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
            sha256Update(&sh, b, 4);
            if (i < 14) w0[i] = v;
            uint32_t ref = 0;
            if (k < sizeof kGoldenRef / sizeof kGoldenRef[0] && kGoldenRef[k][0] == i) ref = kGoldenRef[k++][1];
            if (v) nonZero++;
            if (v != ref) {
                if (diff < 40) {
                    uint32_t h2 = diff / 20;
                    lp[h2] += (uint32_t)snprintf(list[h2] + lp[h2], sizeof list[h2] - lp[h2], "%s%05x:%08x/%08x", lp[h2] ? " " : "", i * 4, v, ref);
                }
                diff++;
            }
        }
        sha256Final(&sh, h);
        for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
        strK(P, "sha256", hex); putK(P, "non-zero", nonZero); putK(P, "diff-words", diff);
        strK(P, "diff-list", list[0]); strK(P, "diff-list2", list[1]);
        head = fGtx1050 ?
            (w0[0] == 0 && w0[2] == 2 && fGrZcullSize && w0[9] == fGrZcullSize &&
             fGrPmSize && w0[12] == fGrPmSize && (w0[13] == 1 || w0[13] == 2)) :
            (w0[0] == 0 && w0[1] == 0x31d00 && w0[2] == 2 && w0[9] == 0x50400 &&
             (w0[12] == 0x1d00 || w0[12] == 0x1800) && (w0[13] == 1 || w0[13] == 2));
        strK(P, "header-ok", head ? "Yes" : "No");
        if (fGtx1050) {
            char hb[192];
            snprintf(hb, sizeof hb, "w0=%08x w1=%08x w2=%08x w9=%08x w12=%08x w13=%08x ctx=%x zcull=%x pm=%x",
                     w0[0], w0[1], w0[2], w0[9], w0[12], w0[13], fGrCtxSize, fGrZcullSize, fGrPmSize);
            strK(P, "header-1c91", hb);
        }
        vW(kGdInst + 0x210, 0); vW(kGdInst + 0x214, 0);
        OSSynchronizeIO();
    }
    putK(P, "ms", (uint32_t)((nowNs() - t0) / 1000000));
    strK(P, "stage", stage);
    const char *r = fail ? fail : !head ? "immagine salvata, intestazione diversa" :
                    diff ? "golden salvato, parole diverse da nouveau" : "golden identico a nouveau";
    strK(P, "result", r);
    PSLOG("golden: %s (%s; diff %u, non zero %u)", r, stage, diff, nonZero);
    return !fail && head;
}

// ===== 0.21.0 (ANALISI_28) + 0.46.0 (v7.0): GR hardware channels & ping-pong Runlist 0 =====
// Relocated USERD (16 KiB = 32 chids * 0x200) and ping-pong Runlist 0 buffers to free BAR1 0x0E000000.
static constexpr uint32_t kGcUserd = 0x0E000000;            // 0x0E000000..0x0E003FFF (chids 0..31)
static constexpr uint32_t kGcRl = 0x0E004000, kGcRl1 = 0x0E005000;   // double-buffered 4 KiB Runlist 0
static constexpr uint32_t kGcBar1Min = 0x0E010000;
static constexpr uint32_t kGcGpfifoOrder = 14u, kGcGpfifoEntries = 1u << kGcGpfifoOrder, kGcGpfifoMask = kGcGpfifoEntries - 1u;
static constexpr uint32_t kGcGpfifoBytes = kGcGpfifoEntries * 8u; // 16384 entries = 128 KiB (32 pages, aligns with Nouveau 7.5)
static constexpr uint32_t kGcGpfifo = kGdBase + 0x500000;         // 0x03500000..0x0351FFFF (free between kMtPa and kJbBase)
static constexpr uint32_t kGcPb = kGdBase + 0xb000, kGcSem = kGdBase + 0xc000, kGcMmio = kGdBase + 0xd000;
static constexpr uint32_t kGcGpfifoVa = 0x560000, kGcPbVa = 0x501000, kGcSemVa = 0x502000, kGcMmioVa = 0x19000;
static constexpr uint32_t kGcChid = 0, kGcTsg = 0, kGcRunl = 0, kGcClass = 0xc1c0, kGcSubc = 1;
static constexpr uint32_t kGcPay0 = 0x47520000u, kGcPay1 = 0x47520001u, kGcPay2 = 0x47520002u, kGcPay3 = 0x47520003u;

// ===== 0.22.0 (ANALISI_29): primo programma compute =====
#include "gr_mt_01.h"        // generato da acr/genera_mt_01.py: kMtProg, kMtQmd, kMtA/B/R, kMtN
#include "gr_compute_01.h"   // generato da acr/genera_compute_01.py: kCpProg, kCpQmd, kCpResultVa, kCpValue
static constexpr uint32_t kCpRes = kGdBase + 0x260000, kCpCode = kGdBase + 0x261000, kCpQmdPa = kGdBase + 0x263000, kCpPush = kGdBase + 0x264000;
static constexpr uint32_t kCpSlm = kGdBase + 0x300000, kCpSlmSize = 0x100000, kCpEnd = kCpSlm + kCpSlmSize;
static constexpr uint32_t kCpCodeVa = 0x504000, kCpQmdVa = 0x506000, kCpSlmVa = 0x100000, kCpFill = 0xDEADBEEFu;
static constexpr uint32_t kCpPushVa = 0x507000;
// Nouveau/0.22 sets PROGRAM_REGION to the shader-heap base immediately
// before the code VA; PROGRAM_OFFSET in QMD then selects kCpCodeVa.
static constexpr uint32_t kCpShaderHeapVa = kCpCodeVa - 0x1000;
static_assert(kCpResultVa == 0x503000, "VA del risultato");
static constexpr uint32_t kMtPa = kGdBase + 0x400000, kMtBytes = kMtN * 4;      // A, B, R + pagina di guardia
static constexpr uint32_t kMtPaA = kMtPa, kMtPaB = kMtPa + 0x10000, kMtPaR = kMtPa + 0x20000;
static_assert(kMtBytes == 0x10000 && kMtA == 0x520000 && kMtB == 0x530000 && kMtR == 0x540000, "buffer di ANALISI_30");

// bit IEEE 754 di un intero (esatto sotto 2^24), senza FPU
static uint32_t floatBits(uint32_t v) {
    if (!v) return 0;
    uint32_t e = 31 - (uint32_t)__builtin_clz(v);
    return ((127 + e) << 23) | ((v << (23 - e)) & 0x7fffff);
}
static uint32_t mtB(uint32_t i) { return i % 7 + 1; }

uint32_t PascalGPU::mtInputA(uint32_t i) const {
    if (fMtDiag == 1) return i == 0 ? floatBits(41) : floatBits(i);
    return floatBits(i);
}
uint32_t PascalGPU::mtInputB(uint32_t i) const {
    if (fMtDiag == 1) return floatBits(1);
    if (fMtDiag == 2) return floatBits(1);
    if (fMtDiag == 3) return floatBits(2);
    return floatBits(mtB(i));
}
uint32_t PascalGPU::mtExpected(uint32_t i) const {
    if (fMtDiag == 1) return floatBits(42);
    if (fMtDiag == 2) return floatBits(i + 1);
    if (fMtDiag == 3) return floatBits(i * 2 + 1);
    return floatBits(i * mtB(i) + 1);
}
const char *PascalGPU::mtDiagName() const {
    switch (fMtDiag) {
    case 1: return "minimal-writeback";
    case 2: return "thread-index";
    case 3: return "data-read";
    default: return "full-multiply-add";
    }
}

// --- 0.24.0: memoria dei lavori (ANALISI_31 §4). Solo VRAM: nessuna PTE di sistema in questa VMM
static constexpr uint32_t kJbBase = 0x04000000, kJbPt = kJbBase, kJbCode = kJbBase + 0x10000, kJbPar = kJbBase + 0x20000, kJbQmd = kJbBase + 0x21000;
static constexpr uint32_t kJbPt2 = kJbBase + 0x30000;             // 32 tabelle: VA 0x1000000-0x4FFFFFF
static constexpr uint32_t kJbData = 0x08000000, kJbEnd = kJbData + 0x4000000;
static constexpr uint32_t kJbCodeVa = 0x800000, kJbParVa = 0x810000, kJbQmdVa = 0x812000, kJbDataVa = 0xa00000, kJbDataVa2 = 0x1000000;
static_assert((kJbDataVa2 >> 21) == 8, "tabelle della versione 2");
static constexpr uint32_t kJbCodeMax = 0x10000, kJbDataMax = 0x4000000, kJbDataMax1 = 0x400000, kJbHdr = 128, kJbParMax = 0x1000;

void PascalGPU::jobMem() {
    for (uint32_t o = 0; o < 0x3000; o += 4) vW(kJbPt + o, 0);                     // tre tabelle: VA 8-10, 10-12 e 12-14 MiB
    for (uint32_t o = 0; o < 0x1000; o += 4) vW(kJbQmd + o, 0);
    for (uint32_t i = 0; i < 3; i++) vW(kGdPd0 + (4 + i) * 16 + 8, gp100Pde(kJbPt + i * 0x1000));
    auto map = [&](uint32_t va, uint32_t pa, uint32_t size, uint32_t flags) {
        for (uint32_t o = 0; o < size; o += 0x1000)
            ptSet(kJbPt + ((((va + o) >> 21) - 4) << 12), ((va + o) >> 12) & 0x1ff, pa + o, flags);
    };
    map(kJbCodeVa, kJbCode, kJbCodeMax, 0x41);              // codice in sola lettura
    map(kJbParVa, kJbPar, kJbParMax, 0x41);                 // 0.25.0: parametri in sola lettura
    map(kJbQmdVa, kJbQmd, 0x1000, 0x1);                     // SKED può aggiornarlo; riscritto a ogni lavoro
    map(kJbDataVa, kJbData, kJbDataMax1, 0x1);              // lavori versione 1: primi 4 MiB
    for (uint32_t o = 0; o < 0x20000; o += 4) vW(kJbPt2 + o, 0);
    for (uint32_t i = 0; i < 32; i++) vW(kGdPd0 + (8 + i) * 16 + 8, gp100Pde(kJbPt2 + i * 0x1000));
    for (uint32_t o = 0; o < kJbDataMax; o += 0x1000) ptSet(kJbPt2, o >> 12, kJbData + o, 0x1);   // versione 2
    for (uint32_t o = 0; o < kGcGpfifoBytes; o += 0x1000) gdPtSet(kGcGpfifoVa + o, kGcGpfifo + o, 0x41); // GPFIFO in sola lettura
    gdPtSet(kGcPbVa, kGcPb, 0x41);
    OSSynchronizeIO();
}

void PascalGPU::cpMem() {
    for (uint32_t o = 0; o < 0x1000; o += 4) vW(kCpRes + o, kCpFill);
    for (uint32_t o = 0; o < 0x2000; o += 4) vW(kCpCode + o, 0);
    const uint64_t *prog = fMt ? kMtProg : kCpProg;
    const uint32_t progWords = fMt ? kMtWords : kCpProgWords;
    for (uint32_t i = 0; i < progWords; i++) { vW(kCpCode + i * 8, (uint32_t)prog[i]); vW(kCpCode + i * 8 + 4, (uint32_t)(prog[i] >> 32)); }
    uint32_t qmd[64];
    for (uint32_t i = 0; i < 64; i++) qmd[i] = fMt ? kMtQmd[i] : kCpQmd[i];
    // Nouveau/0.22 QMD v2.1: the generated NAK image carries a host-side
    // reference address (0x3ffffe0000) in the root constant-buffer slot.
    // That address is not mapped by this channel VMM and produced the real
    // 0x3ffffe0000 MMU fault on the Lenovo.  Both the single-work-item and
    // multi-thread QMDs must name the mapped push page in byte VA form; only
    // the size field remains shifted.
    if (!fMt) { qmd[12] = 1; qmd[13] = 1; qmd[14] = 1; }
    else { qmd[12] = (fMtThreads + 63) / 64; qmd[13] = 1; qmd[14] = 1; }
    if (fMt) {
        putK("mt", "threads", fMtThreads); strK("mt", "mode", mtDiagName());
        putK("mt", "qmd-grid-x", qmd[12]); putK("mt", "qmd-grid-y", qmd[13]); putK("mt", "qmd-grid-z", qmd[14]);
        putK("mt", "qmd-cbuf-va", kCpPushVa); putK("mt", "qmd-cbuf-bytes", 0x1000);
        putK("mt", "entry-va", kCpShaderHeapVa); putK("mt", "entry-offset", kCpCodeVa - kCpShaderHeapVa);
        putK("mt", "gprs", 17); putK("mt", "local-size-x", 64); putK("mt", "smem-bytes", 0); putK("mt", "slm-bytes", 0);
        putK("mt", "threadid-source", 0x25); putK("mt", "ctaid-source", 0x21);
    }
    qmd[32] = kCpPushVa;
    qmd[33] = (uint32_t)(((uint64_t)kCpPushVa >> 36) & 0x1ffffu) | (0x100u << 19);
    for (uint32_t o = 0; o < 0x1000; o += 4) vW(kCpQmdPa + o, o < 256 ? qmd[o / 4] : 0);
    if (!fMt) {
        for (uint32_t o = 0; o < 0x1000; o += 4) vW(kCpPush + o, 0);
        vW(kCpPush + 0x28, kCpResultVa); vW(kCpPush + 0x2c, 0);
    }
    if (fMt) {
        for (uint32_t i = 0; i < kMtN; i++) { vW(kMtPaA + i * 4, mtInputA(i)); vW(kMtPaB + i * 4, mtInputB(i)); }
        for (uint32_t o = 0; o < 0x11000; o += 4) vW(kMtPaR + o, kCpFill);
        for (uint32_t o = 0; o < 0x10000; o += 0x1000) {
            gdPtSet(kMtA + o, kMtPaA + o, 1);
            gdPtSet(kMtB + o, kMtPaB + o, 1);
        }
        for (uint32_t o = 0; o < 0x11000; o += 0x1000) gdPtSet(kMtR + o, kMtPaR + o, 1);
        for (uint32_t o = 0; o < 0x1000; o += 4) vW(kCpPush + o, 0);
        vW(kCpPush + 0x28, kMtA); vW(kCpPush + 0x2c, 0);
        vW(kCpPush + 0x30, kMtB); vW(kCpPush + 0x34, 0);
        vW(kCpPush + 0x38, kMtR); vW(kCpPush + 0x3c, 0);
        vW(kCpPush + 0x40, fMtThreads);
    }
    for (uint32_t o = 0; o < kCpSlmSize; o += 4) vW(kCpSlm + o, 0);
    gdPtSet(kCpResultVa, kCpRes, 1);
    gdPtSet(kCpCodeVa, kCpCode, 1); gdPtSet(kCpCodeVa + 0x1000, kCpCode + 0x1000, 1);
    gdPtSet(kCpQmdVa, kCpQmdPa, 1);
    // The MT QMD still consumes the root push-constant page (three buffer
    // addresses and the element count).  Keep this mapping for both paths;
    // omitting it produced the next real fault at VA 0x507000.
    gdPtSet(kCpPushVa, kCpPush, 1);
    for (uint32_t o = 0; o < kCpSlmSize; o += 0x1000) gdPtSet(kCpSlmVa + o, kCpSlm + o, 1);
    OSSynchronizeIO();
}
bool PascalGPU::cpMemOk() {
    const uint64_t *prog = fMt ? kMtProg : kCpProg;
    const uint32_t progWords = fMt ? kMtWords : kCpProgWords;
    for (uint32_t i = 0; i < progWords; i++)
        if (vR(kCpCode + i * 8) != (uint32_t)prog[i] || vR(kCpCode + i * 8 + 4) != (uint32_t)(prog[i] >> 32)) return false;
    uint32_t qmd[64];
    for (uint32_t i = 0; i < 64; i++) qmd[i] = fMt ? kMtQmd[i] : kCpQmd[i];
    if (!fMt) { qmd[12] = 1; qmd[13] = 1; qmd[14] = 1; }
    else { qmd[12] = (fMtThreads + 63) / 64; qmd[13] = 1; qmd[14] = 1; }
    qmd[32] = kCpPushVa;
    qmd[33] = (uint32_t)(((uint64_t)kCpPushVa >> 36) & 0x1ffffu) | (0x100u << 19);
    for (uint32_t i = 0; i < 64; i++) if (vR(kCpQmdPa + i * 4) != qmd[i]) return false;
    if (fMt) {
        for (uint32_t i = 0; i < kMtN; i++) if (vR(kMtPaA + i * 4) != mtInputA(i) || vR(kMtPaB + i * 4) != mtInputB(i)) return false;
        for (uint32_t o = 0; o < 0x11000; o += 4) if (vR(kMtPaR + o) != kCpFill) return false;
        if (vR(kCpPush + 0x28) != kMtA || vR(kCpPush + 0x30) != kMtB || vR(kCpPush + 0x38) != kMtR ||
            vR(kCpPush + 0x40) != fMtThreads) return false;
        for (uint32_t o = 0; o < 0x10000; o += 0x1000)
            if (gdPtGet(kMtA + o) != (((uint64_t)kMtPaA + o) >> 4 | 1) || gdPtGet(kMtB + o) != (((uint64_t)kMtPaB + o) >> 4 | 1)) return false;
        for (uint32_t o = 0; o < 0x11000; o += 0x1000)
            if (gdPtGet(kMtR + o) != (((uint64_t)kMtPaR + o) >> 4 | 1)) return false;
        putK("mt", "pt-a-pages", 16); putK("mt", "pt-b-pages", 16); putK("mt", "pt-r-pages", 17); putK("mt", "pt-errors", 0);
    }
    if (!fMt && (vR(kCpPush + 0x28) != kCpResultVa || vR(kCpPush + 0x2c) != 0)) return false;
    for (uint32_t o = 0; o < 0x1000; o += 4) if (vR(kCpRes + o) != kCpFill) return false;
    return gdPtGet(kCpQmdVa) == ((kCpQmdPa >> 4) | 1) && gdPtGet(kCpResultVa) == ((kCpRes >> 4) | 1) &&
           gdPtGet(kCpCodeVa) == ((kCpCode >> 4) | 1) && gdPtGet(kCpPushVa) == ((kCpPush >> 4) | 1) &&
           gdPtGet(kCpSlmVa) == ((kCpSlm >> 4) | 1);
}
// errori di GPC, TPC e SM (2 GPC: 2 e 3 TPC), risultato del programma
void PascalGPU::cpReport(const char *fail, const char *stage, bool launched) {
    const char *P = fMt ? "mt" : "cp";
    char t[220]; uint32_t p = 0;
    const uint32_t tpcs[2] = { fTpcNr[0], fTpcNr[1] };
    t[0] = 0;
    for (uint32_t g = 0; g < 2; g++) {
        p += (uint32_t)snprintf(t + p, sizeof t - p, "%sG%u %08x", p ? " " : "", g, rd32(0x500000 + g * 0x8000 + 0x2c90));
        for (uint32_t k = 0; k < tpcs[g]; k++) {
            uint32_t u = 0x504000 + g * 0x8000 + k * 0x800;
            p += (uint32_t)snprintf(t + p, sizeof t - p, " T%u %x/%x/%x", k, rd32(u + 0x508), rd32(u + 0x648), rd32(u + 0x650));
        }
    }
    strK(P, "gpc-tpc-sm", t);
    snprintf(t, sizeof t, "400108 %08x 400118 %08x 400100 %08x 400700 %08x 407020 %08x 404000 %08x 404600 %08x",
             rd32(0x400108), rd32(0x400118), rd32(0x400100), rd32(0x400700), rd32(0x407020), rd32(0x404000), rd32(0x404600));
    strK(P, "gr-traps", t);
    if (fMt) { strK(P, "launched", launched ? "Yes" : "No"); strK(P, "stage", stage); mtReport(fail, launched); return; }
    uint32_t v = vR(kCpRes), neighbours = 0, patternBad = 0, guardChanged = 0;
    // The NAK double_gid shader intentionally writes 64 results.  The other
    // 63 words are expected neighbors, not an out-of-bounds write.
    for (uint32_t i = 0; i < 64; i++) {
        uint32_t got = vR(kCpRes + i * 4), want = i * 2;
        if (got != want) patternBad++;
        if (i && got != kCpFill) neighbours++;
    }
    for (uint32_t o = 64 * 4; o < 0x1000; o += 4)
        if (vR(kCpRes + o) != kCpFill) guardChanged++;
    putK(P, "value", v); putK(P, "neighbours-changed", neighbours);
    putK(P, "pattern-words", 64); putK(P, "pattern-bad", patternBad);
    putK(P, "guard-changed", guardChanged);
    strK(P, "launched", launched ? "Yes" : "No"); strK(P, "stage", stage);
    bool good = launched && v == kCpValue && patternBad == 0 && guardChanged == 0;
    strK(P, "result", fail ? fail : good ? "programma compute eseguito: valore scritto" :
              v == kCpFill ? "lancio finito ma valore non scritto" : "valore inatteso");
    PSLOG("cp: valore 0x%08x, vicini cambiati %u, pattern errati %u, guardia %u, %s", v, neighbours, patternBad, guardChanged, stage);
}

void PascalGPU::mtReport(const char *fail, bool launched) {
    const char *P = "mt";
    uint32_t good = 0, bad = 0, unwritten = 0, guard = 0, inBad = 0, pos = 0;
    char l[200]; l[0] = 0;
    for (uint32_t i = 0; i < fMtThreads; i++) {
        uint32_t v = vR(kMtPaR + i * 4), want = mtExpected(i);
        if (v == want) good++;
        else {
            if (v == kCpFill) unwritten++;
            if (bad < 4) pos += (uint32_t)snprintf(l + pos, sizeof l - pos, "%s%u:%08x/%08x", pos ? " " : "", i, v, want);
            bad++;
        }
        if (vR(kMtPaA + i * 4) != mtInputA(i) || vR(kMtPaB + i * 4) != mtInputB(i)) inBad++;
    }
    for (uint32_t i = fMtThreads; i < kMtN; i++) if (vR(kMtPaR + i * 4) != kCpFill) guard++;
    for (uint32_t o = 0x10000; o < 0x11000; o += 4) if (vR(kMtPaR + o) != kCpFill) guard++;
    putK(P, "threads", fMtThreads); putK(P, "good", good); putK(P, "bad", bad); putK(P, "unwritten", unwritten);
    putK(P, "guard-changed", guard); putK(P, "inputs-changed", inBad);
    strK(P, "first-bad", l);
    uint64_t ta = (uint64_t)vR(kGcSem + 0x38) | ((uint64_t)vR(kGcSem + 0x3c) << 32);
    uint64_t tb = (uint64_t)vR(kGcSem + 0x28) | ((uint64_t)vR(kGcSem + 0x2c) << 32);
    bool tok = launched && vR(kGcSem + 0x30) == kGcPay3 && tb > ta && tb - ta < 0xffffffffull;
    putK(P, "gpu-ns", tok ? (uint32_t)(tb - ta) : 0);
    bool ok = launched && good == fMtThreads && guard == 0 && inBad == 0;
    strK(P, "result", fail ? fail : ok ? "tutti i risultati giusti" :
              unwritten == kMtN ? "lancio finito ma nessun valore scritto" : "risultati sbagliati");
    PSLOG("mt: giusti %u, sbagliati %u, non scritti %u, guardia %u", good, bad, unwritten, guard);
}

// --- 0.26.0: canale di copia LCE2 (chid 1, runlist 5), VMM propria con il buffer di RAM
static constexpr uint32_t kCxBase = 0x05000000, kCxInst = kCxBase, kCxPd3 = kCxBase + 0x1000, kCxPd2 = kCxBase + 0x2000;
static constexpr uint32_t kCxPd1 = kCxBase + 0x3000, kCxPd0 = kCxBase + 0x4000, kCxRl = kCxBase + 0x5000;
static constexpr uint32_t kCxGpfifo = kCxBase + 0x6000, kCxPb = kCxBase + 0x7000, kCxSem = kCxBase + 0x8000;
static constexpr uint32_t kCxPt = kCxBase + 0x10000;        // 35 tabelle: 1 di controllo, 2 per la RAM, 32 per i dati
static constexpr uint32_t kCxCtlVa = 0x106000, kCxRamVa = 0x400000, kCxBytes = 0x400000, kCxChid = 1, kCxTsg = 1;
static constexpr uint32_t kCxUserd = kGcUserd + 0x200;      // passo 0x200 tra i canali (traccia: chid 0, 1, 2)

const char *PascalGPU::cxOpen() {
    fCxOn = false;
    if (!(fPci->configRead16(kIOPCIConfigCommand) & 0x4)) return "bus master spento";
    if (!(rd32(NV_PMC_ENABLE) & kCmdEngnPmc)) return "LCE2 spento";
    if (!fCxBuf) {
        fCxBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut, kCxBytes, 0x00000000FFFFF000ULL);
        if (fCxBuf && fCxBuf->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(fCxBuf);
        if (!fCxBuf) return "buffer RAM";
        fCxDma = IODMACommand::withSpecification(kIODMACommandOutputHost64, 32, 0, IODMACommand::kMapped, 0, 4096);
        if (!fCxDma || fCxDma->setMemoryDescriptor(fCxBuf) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fCxDma); fCxBuf->complete(); OSSafeReleaseNULL(fCxBuf); return "IODMACommand";
        }
    }
    // strutture e tabelle
    for (uint32_t o = 0; o < 0x9000; o += 4) vW(kCxBase + o, 0);
    for (uint32_t o = 0; o < 35 * 0x1000; o += 4) vW(kCxPt + o, 0);
    vW(kCxPd3, gp100Pde(kCxPd2)); vW(kCxPd2, gp100Pde(kCxPd1)); vW(kCxPd1, gp100Pde(kCxPd0));
    vW(kCxPd0 + 0 * 16 + 8, gp100Pde(kCxPt));
    for (uint32_t i = 0; i < 2; i++) vW(kCxPd0 + (2 + i) * 16 + 8, gp100Pde(kCxPt + (1 + i) * 0x1000));
    for (uint32_t i = 0; i < 32; i++) vW(kCxPd0 + (64 + i) * 16 + 8, gp100Pde(kCxPt + (3 + i) * 0x1000));
    for (uint32_t i = 0; i < 3; i++) ptSet(kCxPt, (kCxCtlVa >> 12) + i, kCxGpfifo + i * 0x1000, 1);
    for (uint32_t o = 0; o < kJbDataMax; o += 0x1000) ptSet(kCxPt + 3 * 0x1000, o >> 12, kJbData + o, 1);   // VA = PA
    UInt64 off = 0; uint32_t page = 0;
    while (off < kCxBytes) {
        IODMACommand::Segment64 seg[16]; UInt32 n = 16;
        if (fCxDma->genIOVMSegments(&off, seg, &n) != kIOReturnSuccess || !n) return "segmenti del buffer RAM";
        for (UInt32 i = 0; i < n; i++) {
            if ((seg[i].fIOVMAddr & 0xfff) || (seg[i].fLength & 0xfff) || seg[i].fIOVMAddr + seg[i].fLength > (1ULL << 32)) return "segmento non valido";
            for (UInt64 o = 0; o < seg[i].fLength; o += 0x1000) {
                if (page >= kCxBytes / 0x1000) return "troppe pagine";
                ptSet(kCxPt + 0x1000, page++, seg[i].fIOVMAddr + o, kPteSys);
            }
        }
    }
    if (page != kCxBytes / 0x1000) return "pagine mancanti";
    vW(kCxInst + 0x200, kCxPd3 | (1u << 10) | (1u << 11)); vW(kCxInst + 0x208, 0xffffffffu); vW(kCxInst + 0x20c, 0x0001ffffu);
    static const struct { uint32_t off, val; } ramfc[] = {
        { 0x08, kCxUserd }, { 0x0c, 0 }, { 0x10, 0x0000face }, { 0x30, 0xfffff902 }, { 0x48, kCxCtlVa }, { 0x4c, 9u << 16 },
        { 0x84, 0x20400000 }, { 0x94, 0x30000fff }, { 0x9c, 0x00000100 }, { 0xac, 0x0000001f }, { 0xb8, 0xf8000000 }, { 0xe4, 0 },
        { 0xe8, kCxChid }, { 0xf8, 0x10003080 }, { 0xfc, 0x10000010 } };
    for (const auto &r : ramfc) vW(kCxInst + r.off, r.val);
    for (uint32_t o = 0; o < 0x200; o += 4) vW(kCxUserd + o, 0);
    vW(kCxRl + 0x0, (1u << 26) | (128u << 18) | (3u << 14) | 0x2000u | kCxTsg); vW(kCxRl + 0x4, 0);
    vW(kCxRl + 0x8, kCxChid); vW(kCxRl + 0xc, kCxInst >> 12);
    OSSynchronizeIO();
    if (vR(kCxInst + 0x200) != (kCxPd3 | (1u << 10) | (1u << 11)) || vR(kCxRl + 0xc) != kCxInst >> 12) return "strutture rilette diverse";
    waitReg(NV_MMU_CTRL, 0x00ff0000, true, 2000);
    wr32(NV_MMU_INV_PDB, (kCxPd3 >> 12) << 4); wr32(NV_MMU_INV_PDB_HI, 0); wr32(NV_MMU_INV_TRIGGER, 0x80000001);
    if (!waitReg(NV_MMU_CTRL, 0x00008000, true, 2000)) return "TLB della copia";
    // registri della FIFO: precheck, poi canale e runlist 5 (USERD comune già impostato dal canale GR)
    if (rd32(NV_PFIFO_RL_BLOCK) & (1u << kCmdRunl)) return "runlist 5 bloccata";
    if (rd32(NV_PFIFO_RL_INFO + kCmdRunl * 8) & 0x00100000) return "runlist 5 in aggiornamento";
    mask32(NV_PPBDMA_13C + kCmdPbdma * 0x2000, 0x10000100, 0);
    wr32(NV_PPBDMA_INTR + kCmdPbdma * 0x2000, 0xffffffff);
    mask32(NV_PCCSR_CTRL + kCxChid * 8, 0x000f0000, kCmdRunl << 16);
    wr32(NV_PCCSR_INST + kCxChid * 8, 0x80000000u | (kCxInst >> 12));
    mask32(NV_PCCSR_CTRL + kCxChid * 8, 0x400, 0x400);
    wr32(NV_PFIFO_RL_BASE, kCxRl >> 12);
    wr32(NV_PFIFO_RL_SUBMIT, (kCmdRunl << 20) | 2);
    fCxOn = true; fCxPut = 0; fCxSeq = 0;
    if (!waitReg(NV_PFIFO_RL_INFO + kCmdRunl * 8, 0x00100000, false, 100000)) return "runlist 5 non accettata";
    // prova: RAM -> VRAM -> RAM di 64 KiB con un disegno noto
    uint32_t *h = (uint32_t *)fCxBuf->getBytesNoCopy();
    for (uint32_t i = 0; i < 0x4000; i++) { h[i] = i * 2654435761u ^ 0x5a5a1234u; h[0x4000 + i] = 0xdeadbeefu; }
    OSSynchronizeIO();
    if (!cxCopy(kCxRamVa, kJbData, 0x10000) || !cxCopy(kJbData, kCxRamVa + 0x10000, 0x10000)) return "copia di prova";
    for (uint32_t i = 0; i < 0x4000; i++) if (h[0x4000 + i] != h[i]) return "copia di prova diversa";
    bzero(h, kCxBytes);                                     // 0.28.0: zona dati a zero all'apertura (i lavori v4 la conservano)
    OSSynchronizeIO();
    for (uint32_t o = 0; o < kJbDataMax; o += kCxBytes) if (!cxCopy(kCxRamVa, kJbData + o, kCxBytes)) return "azzeramento della zona dati";
    return nullptr;
}

// una copia a righe da 4 KiB (bytes multiplo di 4096) con semaforo a quattro parole; max 5 s
bool PascalGPU::cxCopy(uint32_t src, uint32_t dst, uint32_t bytes) {
    if (!fCxOn || !bytes || (bytes & 0xfff)) return false;
    uint32_t seq = ++fCxSeq, pay = 0x43500000u | (seq & 0xfffff), pbo = (seq & 15) * 0x100;
    const uint32_t semVa = kCxCtlVa + 0x2000;
    const uint32_t w[] = { pbHdr(kCeSubc, 0x000, 1), kCeClass, pbHdr(kCeSubc, 0x240, 3), 0, semVa, pay,
                           pbHdr(kCeSubc, 0x400, 8), 0, src, 0, dst, 0x1000, 0x1000, 0x1000, bytes >> 12,
                           pbHdr(kCeSubc, 0x300, 1), kChLaunch4 };
    const uint32_t n = (uint32_t)(sizeof w / sizeof w[0]);
    for (uint32_t i = 0; i < n; i++) vW(kCxPb + pbo + i * 4, w[i]);
    vW(kCxGpfifo + (fCxPut & 511) * 8, kCxCtlVa + 0x1000 + pbo);
    vW(kCxGpfifo + (fCxPut & 511) * 8 + 4, n << 10);
    fCxPut = (fCxPut + 1) & 511;
    OSSynchronizeIO();
    (void)vR(kCxGpfifo);
    vW(kCxUserd + 0x8c, fCxPut);
    OSSynchronizeIO();
    (void)vR(kCxUserd + 0x8c);
    uint64_t t0 = nowNs();
    for (uint32_t i = 0;; i++) {
        if (vR(kCxSem) == pay) break;
        if ((rd32(NV_CE_INTR + kCeRegBase) & 0x4) || rd32(NV_PFIFO_MMU_FAULT_ID) || nowNs() - t0 > 5000000000ull) return false;
        if (i < 5000) IODelay(2); else IOSleep(1);
    }
    OSSynchronizeIO();
    return true;
}

bool PascalGPU::cxStop() {
    if (!fCxOn) return true;
    mask32(NV_PCCSR_CTRL + kCxChid * 8, 0x800, 0x800);
    wr32(NV_PFIFO_PREEMPT, 0x01000000u | kCxTsg);
    bool ok = waitReg(NV_PFIFO_PREEMPT, 0x00100000, false, 500000);
    wr32(NV_PFIFO_RL_SUBMIT, (kCmdRunl << 20) | 0);
    ok = waitReg(NV_PFIFO_RL_INFO + kCmdRunl * 8, 0x00100000, false, 100000) && ok;
    wr32(NV_PCCSR_INST + kCxChid * 8, 0);
    fCxOn = false;
    return ok && rd32(NV_PCCSR_INST + kCxChid * 8) == 0;
}

bool PascalGPU::chanStop() {
    bool cxOk = cxStop();                                   // 0.26.0: prima il canale di copia
    bool ok = true;
    // 0.46.0 (v7.0): disable and preempt every active hardware GR channel
    for (uint32_t i = 0; i < kNvMaxHwCh; i++) {
        if (!fNvCh[i].hwUp && i != 0) continue;
        const uint32_t chid = fNvCh[i].hwUp ? fNvCh[i].chid : kGcChid;
        const uint32_t tsg = fNvCh[i].hwUp ? fNvCh[i].tsg : kGcTsg;
        mask32(NV_PCCSR_CTRL + chid * 8, 0x800, 0x800);
        wr32(NV_PFIFO_PREEMPT, 0x01000000u | tsg);
        ok = waitReg(NV_PFIFO_PREEMPT, 0x00100000, false, 500000) && ok;
    }
    wr32(NV_PFIFO_RL_SUBMIT, (kGcRunl << 20) | 0);
    ok = waitReg(NV_PFIFO_RL_INFO + kGcRunl * 8, 0x00100000, false, 100000) && ok;
    for (uint32_t i = 0; i < kNvMaxHwCh; i++) {
        if (!fNvCh[i].hwUp && i != 0) continue;
        const uint32_t chid = fNvCh[i].hwUp ? fNvCh[i].chid : kGcChid;
        wr32(NV_PCCSR_INST + chid * 8, 0);
        fNvCh[i].hwUp = false;
    }
    fNvHwChActive = 0;
    wr32(NV_PFIFO_RL_BASE, 0);
    wr32(NV_PFIFO_USERD_BAR1, fSavedUserd);
    const bool stopped = ok && rd32(NV_PCCSR_INST + kGcChid * 8) == 0;
    if (stopped) fNvMayUse = false;                         // 0.41.0: the GR channel no longer runs user PTEs
    return cxOk && stopped;
}

// true se GPC/TPC/SM, GR, PFIFO o MMU segnalano un errore; il dettaglio va in t
bool PascalGPU::jobErrors(char *t, uint32_t n) {
    uint32_t e108 = rd32(0x400108), e100 = rd32(0x400100), f = rd32(NV_PFIFO_MMU_FAULT_ID), c18 = rd32(0x409c18);
    uint32_t pf = rd32(NV_PFIFO_INTR), p = 0, any = e108 | e100 | f | c18 | pf;
    const uint32_t tpcs[2] = { fTpcNr[0], fTpcNr[1] };
    p += (uint32_t)snprintf(t + p, n - p, "400108 %08x 400100 %08x 409c18 %08x 2100 %08x 259c %08x", e108, e100, c18, pf, f);
    if (f) {
        uint32_t u = (uint32_t)__builtin_ctz(f), fb = NV_PFIFO_FAULT_INFO + u * 0x10;
        p += (uint32_t)snprintf(t + p, n - p, " fault unita %u va %08x%08x tipo %08x", u, rd32(fb + 8), rd32(fb + 4), rd32(fb + 0xc));
    }
    for (uint32_t g = 0; g < 2; g++) {
        uint32_t gp = rd32(0x500000 + g * 0x8000 + 0x2c90); any |= gp;
        // 0.34.0: per-TPC registers are diagnostic only and the absent TPC answers
        // with a PRI timeout (0xbadf1300, ~hundreds of us); read them only when an
        // error is already known so the success path stays cheap.
        if (!any) continue;
        if (gp) p += (uint32_t)snprintf(t + p, n - p, " G%u %08x", g, gp);
        // 0.41.0: PROP (ROP) trap detail, gf100_gr_trap_gpc_rop: 0x420 status, 0x434/0x438/0x43c info
        if ((gp & 1) && p + 48 < n) {
            const uint32_t r = 0x500000 + g * 0x8000;
            p += (uint32_t)snprintf(t + p, n - p, " ROP%u %08x %08x %08x %08x", g, rd32(r + 0x420), rd32(r + 0x434),
                                    rd32(r + 0x438), rd32(r + 0x43c));
        }
        for (uint32_t k = 0; k < tpcs[g]; k++) {
            uint32_t u = 0x504000 + g * 0x8000 + k * 0x800, a = rd32(u + 0x508), b = rd32(u + 0x648), c = rd32(u + 0x650);
            // These per-TPC offsets are diagnostic state, not sticky error
            // bits.  On Lenovo the absent third TPC reports the documented
            // 0xbadf1300 sentinel; treating any non-zero value here as a
            // fault made the generic session/job ABI fail before submission.
            // Sticky faults are already covered by 0x400100/0x400108,
            // 0x409c18, PFIFO interrupt and MMU fault registers above.
            if ((a | b | c) && p + 40 < n) p += (uint32_t)snprintf(t + p, n - p, " G%uT%u %x/%x/%x", g, k, a, b, c);
        }
    }
    return any != 0;
}

// gp100_temp_get: bit 29 = valido, gradi = (valore & 0x1fff8) >> 8. Sola lettura
int PascalGPU::gpuTemp() {
    if (fGone || !fMmio) return -1;
    uint32_t v = rd32(0x020460);
    return (v & 0x20000000) && v != 0xffffffffu ? (int)((v & 0x1fff8) >> 8) : -1;
}

IOReturn PascalGPU::cpOpen(uint64_t out[2]) {
    if (!fCmdLock) return kIOReturnNotReady;
    uint64_t seq = 0;
    // 0.41.0: bump the generation under the lock and before the session can turn live, so no bind can
    // be recorded against the previous generation once goldenMem has rebuilt the tables.
    // 0.42.0 review: the fSession check, the open-in-progress flag and the bump share one lock hold,
    // so a racing cpOpen can never bump the generation of a session that just went live.
    IOLockLock(fCmdLock);
    if (fSession || fCpOpening) { out[0] = fSession; IOLockUnlock(fCmdLock); return kIOReturnBusy; }
    fCpOpening = true;
    fOpenGen++;
    fJobSeq = 0;
    IOLockUnlock(fCmdLock);
    IOReturn r = runCommand(15, &seq);                      // ACR, FECS, golden, canale (grchTest con fOpening)
    IOLockLock(fCmdLock); fCpOpening = false; IOLockUnlock(fCmdLock);
    out[0] = fSession; out[1] = seq;
    return r != kIOReturnSuccess ? r : fSession == 1 ? kIOReturnSuccess : kIOReturnNotReady;
}

void PascalGPU::cpStatus(uint64_t out[4]) {
    out[0] = fSession; out[1] = fJobDone; out[2] = fJobSeq; out[3] = fResetCount;
    if (fCmdLock && IOLockTryLock(fCmdLock)) {              // non durante un reset o un lavoro
        int t = gpuTemp();
        if (t >= 0) { putK("job", "temp-now", (uint32_t)t); strK("job", "temp-valid", "Yes"); }
        else strK("job", "temp-valid", "No");
        IOLockUnlock(fCmdLock);
    }
}

IOReturn PascalGPU::cpClose(uint64_t out[1], bool admin, uint32_t self) {
    if (!fCmdLock || !IOLockTryLock(fCmdLock)) return kIOReturnBusy;
    IOReturn r = kIOReturnSuccess;
    bool nat = false;                                       // 0.42.0 review: native contexts still open
    for (uint32_t c = 1; c <= kNvClients; c++) nat |= fNvCtx[c].used && c != self;   // others' contexts
    if (fSession != 1) r = kIOReturnNotOpen;
    else if (nat && !admin) r = kIOReturnExclusiveAccess;  // only an administrator may close under them
    else {
        bool ok = chanStop();
        OSSafeReleaseNULL(fJobMap);                         // 0.29.0
        strK("job", "closed", ok ? "Yes" : "No");
        strK("job", "unmapped", fJobMap ? "No" : "Yes");
        fSession = ok ? 0 : 2;
        r = ok ? kIOReturnSuccess : kIOReturnError;
    }
    out[0] = fSession;
    IOLockUnlock(fCmdLock);
    return r;
}

// intestazione .pjob (ANALISI_31 §3), little endian, 128 byte
enum { JH_MAGIC = 0, JH_VER = 4, JH_TOTAL = 8, JH_SIZE = 12, JH_SHA = 16, JH_GX = 48, JH_GY = 52, JH_GZ = 56,
       JH_BX = 60, JH_BY = 64, JH_BZ = 68, JH_REGS = 72, JH_CODE = 76, JH_DATA = 80, JH_INIT = 84, JH_OOFF = 88,
       JH_OLEN = 92, JH_PARAM = 96, JH_TMO = 100, JH_IOFF = 104, JH_FLAGS = 108,
       // 0.32.0：v4 旗標 bit1（JH_FLAGS == 3）表示附帶 QMD 擴充欄位，
       // 由 NVK/NAK 的編譯結果提供；flags == 1 的舊工作行為完全不變。
       JH_SMEM = 112, JH_BAR = 116, JH_SLM = 120, JH_CRS = 124 };
// 0.32.0 QMD 擴充欄位上限（皆為 fail-closed）：
//  - shared memory：Pascal 每個 CTA 最多 48 KiB，NAK 以 256 B 對齊；
//  - barrier：QMD BARRIER_COUNT 欄位 5 位元，硬體上限 16；
//  - SLM（每執行緒 local memory）：通道設定 NON_THROTTLED_B = 0x20000 / SM，
//    Pascal 每 SM 最多 64 warps → 每 lane 64 B；超過即拒絕，不得越界寫入；
//  - CRS：沿用 0.31 的 0x800 上限，NAK 給出的較小值照用。
static constexpr uint32_t kJbSmemMax = 0xC000, kJbBarMax = 16, kJbSlmMax = 64, kJbCrsMax = 0x800;

// out: 0 ns della GPU, 1 esito (0 ok, 1 tempo scaduto, 2 errore GPU, 3 semaforo incoerente, 4 copia fallita), 2 sequenza, 3 ms
IOReturn PascalGPU::cpRun(const uint8_t *inl, IOMemoryDescriptor *imd, uint64_t len, uint8_t *outInl, IOMemoryDescriptor *omd, uint64_t resLen, uint64_t out[4]) {
    const char *P = "job";
    const uint64_t t0 = nowNs();
    // 0.33.0: IORegistry updates cost ~10-20 us each; detailed keys are written for the
    // first job of every 64 and for any failed job. Result/seq/errors/gpu-ns stay per job.
    bool verbose = ((fJobSeq + 1) & 63) == 1;
    auto vK = [&](const char *pp, const char *nn, uint32_t vv) { if (verbose) putK(pp, nn, vv); };
    if ((!inl && !imd) || (!outInl && !omd && resLen) || len < kJbHdr + 32 || len > (uint64_t)kJbHdr + kJbCodeMax + kJbParMax + kJbDataMax) return kIOReturnBadArgument;
    // ogni byte del file si legge UNA volta sola: la verifica SHA-256 vale per i byte davvero usati
    auto rdIn = [&](uint64_t off, void *dst, uint32_t n) -> bool {
        if (imd) return imd->readBytes(off, dst, n) == n;
        memcpy(dst, inl + off, n); return true;
    };
    uint8_t f[kJbHdr];
    if (!rdIn(0, f, kJbHdr)) return kIOReturnVMError;
    const uint32_t ver = le32(f, JH_VER);
    if (le32(f, JH_MAGIC) != 0x424f4a50 || (ver < 1 || ver > 4) || le32(f, JH_TOTAL) != len || le32(f, JH_SIZE) != kJbHdr) return kIOReturnBadArgument;
    const uint32_t gx = le32(f, JH_GX), gy = le32(f, JH_GY), gz = le32(f, JH_GZ), bx = le32(f, JH_BX), by = le32(f, JH_BY), bz = le32(f, JH_BZ);
    const uint32_t regs = le32(f, JH_REGS), code = le32(f, JH_CODE), data = le32(f, JH_DATA), init = le32(f, JH_INIT);
    const uint32_t oOff = le32(f, JH_OOFF), oLen = le32(f, JH_OLEN), param = le32(f, JH_PARAM), tmo = le32(f, JH_TMO);
    const uint32_t dataMax = ver == 1 ? kJbDataMax1 : kJbDataMax;
    const uint32_t ioff = ver == 4 ? le32(f, JH_IOFF) : 0;
    const uint32_t flags = ver == 4 ? le32(f, JH_FLAGS) : 0;
    const bool qext = ver == 4 && flags == 3;               // 0.32.0：QMD 擴充欄位存在
    for (uint32_t i = ver == 4 ? (qext ? kJbHdr : 112) : 104; i < kJbHdr; i += 4) if (le32(f, i)) return kIOReturnBadArgument;
    if (ver == 4 && ((flags != 1 && flags != 3) || (ioff & 0xfff) || (init & 0xfff) || (uint64_t)ioff + init > data)) return kIOReturnBadArgument;
    // 擴充欄位逐項驗證；任何超出範圍的值都在觸碰 GPU 之前拒絕。
    const uint32_t xSmem = qext ? le32(f, JH_SMEM) : 0, xBar = qext ? le32(f, JH_BAR) : 0;
    const uint32_t xSlm = qext ? le32(f, JH_SLM) : 0, xCrs = qext ? le32(f, JH_CRS) : 0x800;
    if (xSmem > kJbSmemMax || (xSmem & 0xff) || xBar > kJbBarMax || xSlm > kJbSlmMax || (xSlm & 0xf) ||
        xCrs > kJbCrsMax || (xCrs & 0xf)) return kIOReturnBadArgument;
    if (!gx || !gy || !gz || !bx || !by || !bz || gx > 65535 || gy > 65535 || gz > 65535 || bx > 1024 || by > 1024 || bz > 1024) return kIOReturnBadArgument;
    const uint64_t perGroup = (uint64_t)bx * by * bz, groups = (uint64_t)gx * gy * gz;
    if (perGroup > 1024 || groups > 16777216 || perGroup * groups > 16777216) return kIOReturnBadArgument;
    if (!regs || regs > 64 || !code || code > kJbCodeMax - 0x1000 || (code & 31) || !data || data > dataMax || (data & 3) || (init & 3) ||
        init > data || oOff > data || (!oLen && ver != 4) || oLen > data - oOff || (oOff & 3) || (oLen & 3) || oLen != resLen || param > kJbParMax ||
        (param & 15) || !tmo || tmo > 10000) return kIOReturnBadArgument;
    if ((uint64_t)kJbHdr + code + param + init != len) return kIOReturnBadArgument;

    vK(P, "grid-x", gx); vK(P, "grid-y", gy); vK(P, "grid-z", gz);
    vK(P, "block-x", bx); vK(P, "block-y", by); vK(P, "block-z", bz);
    vK(P, "regs", regs); vK(P, "param-bytes", param); vK(P, "data-bytes", data);
    vK(P, "output-offset", oOff); vK(P, "output-bytes", oLen);

    if (!fCmdLock || !IOLockTryLock(fCmdLock)) return kIOReturnBusy;
    if (fSession != 1 || fGone || !fMmio) { uint32_t st = fSession; IOLockUnlock(fCmdLock); return st == 2 ? kIOReturnNotReady : kIOReturnNotOpen; }
    // 0.41.0: native pushes leave GR state (SLM, cbufs, program region) at user VAs that are gone once
    // their client closes; a legacy job would inherit it and fault. Needs a fresh session.
    if (fNvUsedGen && fNvUsedGen == fOpenGen) {
        strK(P, "result", "sessione usata da push nativi: serve reset + prepare per i lavori .pjob");
        IOLockUnlock(fCmdLock); return kIOReturnNotPermitted;
    }
    int tc = gpuTemp();                                     // limite di temperatura con isteresi 85/80
    if (tc >= 0) { if (tc > 85) fHot = true; else if (tc < 80) fHot = false; }
    vK(P, "temp-before", tc >= 0 ? (uint32_t)tc : 0xffffffffu);
    if (fHot && tc >= 0) { strK(P, "result", "GPU troppo calda: lavoro rifiutato"); IOLockUnlock(fCmdLock); return kIOReturnNoResources; }
    const uint32_t cpLen = code + param;
    uint8_t *cb = (uint8_t *)IOMalloc(cpLen);
    if (!cb) { IOLockUnlock(fCmdLock); return kIOReturnNoMemory; }
    const uint64_t m0 = nowNs();
    const bool kept = fJobMap != nullptr;
    if (kept) fBar1 = fJobMap;                              // in prestito: non si rilascia qui
    else fBar1 = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress1, kIOMapInhibitCache);
    const uint64_t mapNs = nowNs() - m0;
    vK(P, "map-kept", kept ? 1 : 0);
    if (!fBar1 || fBar1->getLength() < kJbEnd) { if (kept) fBar1 = nullptr; else OSSafeReleaseNULL(fBar1); IOFree(cb, cpLen); IOLockUnlock(fCmdLock); return kIOReturnNoMemory; }
    fV = (volatile uint32_t *)fBar1->getVirtualAddress();
    uint8_t *h = (uint8_t *)fCxBuf->getBytesNoCopy();
    IOReturn ret = kIOReturnSuccess;
    uint32_t seq = ++fJobSeq, pay0 = 0x4a000000u | ((seq & 0x7fffff) << 1), pay1 = pay0 | 1, code_ = 0, ms = 0, ns = 0, inUs = 0, outUs = 0;
    uint64_t shaNs = 0, rdNs = 0, cxNs = 0, wrNs = 0, cxOutNs = 0;
    const char *why = nullptr;
    bool stop = false;
    char t[400]; t[0] = 0;
    putK(P, "seq", seq); strK(P, "errors", "");
    const uint64_t e0 = nowNs();
    if (jobErrors(t, sizeof t)) { strK(P, "errors", t); why = "errori già presenti prima del lavoro"; ret = kIOReturnNotReady; stop = true; }
    uint64_t errNs = nowNs() - e0;

    // codice e parametri, poi i dati a blocchi: RAM -> VRAM con il motore di copia, il resto a zero
    Sha256 sh; uint8_t hh[32];
    sha256Init(&sh);
    if (!why) {
        if (!rdIn(kJbHdr, cb, cpLen)) { why = "lettura del file"; ret = kIOReturnVMError; }
        else if (ver >= 3) {                                // firma senza i dati, verificata subito
            uint8_t fz[kJbHdr];
            memcpy(fz, f, kJbHdr);
            bzero(fz + JH_SHA, 32);
            sha256Update(&sh, fz, kJbHdr);
            sha256Update(&sh, cb, cpLen);
            sha256Final(&sh, hh);
            if (memcmp(hh, f + JH_SHA, 32)) { why = "SHA-256 del lavoro diverso"; ret = kIOReturnNotPermitted; }
        } else sha256Update(&sh, cb, cpLen);
    }
    uint64_t c0 = nowNs();
    const uint32_t guardPage = (oOff + oLen + 0xfffu) & ~0xfffu;
    const bool guardArmed = guardPage >= init && guardPage < dataMax && guardPage + 0x1000 <= kJbDataMax;
    bool zeroed = false;
    const uint32_t lim = ver == 4 ? init : data;            // v4: solo i byte nuovi, a IOFF; il resto resta com'e'
    for (uint32_t o = 0; !why && o < lim; o += kCxBytes) {
        uint32_t chunk = lim - o < kCxBytes ? lim - o : kCxBytes, have = o < init ? (init - o < chunk ? init - o : chunk) : 0;
        uint32_t whole = (chunk + 0xfff) & ~0xfffu;
        if (have) {
            uint64_t n0 = nowNs();
            if (!rdIn((uint64_t)kJbHdr + cpLen + o, h, have)) { why = "lettura del file"; ret = kIOReturnVMError; break; }
            uint64_t n1 = nowNs();
            rdNs += n1 - n0;
            if (ver < 3) { sha256Update(&sh, h, have); shaNs += nowNs() - n1; }
            if (have < whole) bzero(h + have, whole - have);
            zeroed = false;
        } else if (!zeroed) { bzero(h, kCxBytes); zeroed = true; }
        OSSynchronizeIO();
        uint64_t n2 = nowNs();
        bool cxIn = cxCopy(kCxRamVa, kJbData + ioff + o, whole);
        cxNs += nowNs() - n2;
        if (!cxIn) { code_ = 4; why = "copia dei dati verso la VRAM fallita: sessione bloccata, serve reset"; stop = true; }
    }
    inUs = (uint32_t)((nowNs() - c0) / 1000);
    // 0.35.0: zero the guard page with one copy-engine transfer instead of
    // 1024 uncached BAR1 writes.
    if (guardArmed && !why) {
        bzero(h, 0x1000);
        OSSynchronizeIO();
        if (!cxCopy(kCxRamVa, kJbData + guardPage, 0x1000)) { code_ = 4; why = "azzeramento guard fallito: sessione bloccata, serve reset"; stop = true; }
    }
    if (!why && ver < 3) {
        sha256Final(&sh, hh);
        if (memcmp(hh, f + JH_SHA, 32)) { why = "SHA-256 del file diverso"; ret = kIOReturnNotPermitted; }
    }
    uint64_t s0 = nowNs(), setupNs = 0, waitNs = 0;
    uint32_t q[64] = {};
    if (!why) {
        // 0.33.0: skip the code upload when the same bytes (SHA-256 + length) are already
        // resident and verified; parameters are written only up to the 256-byte constant
        // buffer size the QMD declares (the shader cannot read beyond it).
        uint8_t csha[32];
        { Sha256 cs; sha256Init(&cs); sha256Update(&cs, cb, code); sha256Final(&cs, csha); }
        const bool codeHit = fCodeValid && fCodeLen == code && !memcmp(csha, fCodeSha, 32);
        if (!codeHit) {
            fCodeValid = false;
            for (uint32_t o = 0; o < code + 0x1000; o += 4) vW(kJbCode + o, o < code ? le32(cb, o) : 0);
        }
        vK(P, "code-cached", codeHit ? 1 : 0);
        const uint32_t parW = (param + 255) & ~255u;
        for (uint32_t o = 0; o < parW; o += 4) vW(kJbPar + o, o < param ? le32(cb, code + o) : 0);
        q[4] = 0x40; q[11] = 0x04014000; q[12] = gx; q[13] = gy; q[14] = gz; q[18] = (bx << 16) | 0x21;
        q[19] = by | (bz << 16); q[30] = regs << 24; q[31] = xCrs;   // flags==1 時 xCrs = 0x800（與 0.31 相同）
        if (param) { q[20] = 1; q[32] = kJbParVa; q[33] = (1u << 18) | ((((param + 255) & ~255u) / 16) << 19); }
        if (qext) {
            // QMDV02_01 欄位位置（clc0c0qmd.h）：SHARED_MEMORY_SIZE 561:544、
            // SHADER_LOCAL_MEMORY_LOW_SIZE 951:928、BARRIER_COUNT 959:955、
            // SHADER_LOCAL_MEMORY_HIGH_SIZE 983:960（NAK 一律為 0）。
            q[17] = (q[17] & ~0x3ffffu) | xSmem;
            q[29] = (q[29] & ~0xffffffu) | xSlm;
            q[29] = (q[29] & ~(0x1fu << 27)) | (xBar << 27);
            vK(P, "qmd-smem", xSmem); vK(P, "qmd-barriers", xBar);
            vK(P, "qmd-slm", xSlm); vK(P, "qmd-crs", xCrs);
        }
        if (verbose) strK(P, "qmd-ext", qext ? "Yes" : "No");
        for (uint32_t i = 0; i < 64; i++) vW(kJbQmd + i * 4, q[i]);
        OSSynchronizeIO();
        bool same = true;
        if (!codeHit) for (uint32_t o = 0; o < code && same; o += 4) same = vR(kJbCode + o) == le32(cb, o);
        else same = vR(kJbCode) == le32(cb, 0) && vR(kJbCode + code - 4) == le32(cb, code - 4);   // spot check
        for (uint32_t i = 0; i < 64 && same; i++) same = vR(kJbQmd + i * 4) == q[i];
        // 0.33.0: sampled parameter readback (every 16th word + last); QMD stays fully verified.
        for (uint32_t o = 0; o < param && same; o += 64) same = vR(kJbPar + o) == le32(cb, code + o);
        if (same && param) same = vR(kJbPar + param - 4) == le32(cb, code + param - 4);
        if (!same) { why = "codice, parametri o QMD riletti diversi"; ret = kIOReturnError; }
        else if (!codeHit) { fCodeValid = true; fCodeLen = code; memcpy(fCodeSha, csha, 32); }
    }
    if (!why) {
        const uint32_t pbo = 0x400 + (seq & 15) * 0x80;
        uint32_t w = 0;
        auto m = [&](uint32_t mthd, uint32_t n, uint32_t v0, uint32_t v1 = 0, uint32_t v2 = 0, uint32_t v3 = 0) {
            const uint32_t v[4] = { v0, v1, v2, v3 };
            vW(kGcPb + pbo + w++ * 4, pbHdr(kGcSubc, mthd, n));
            for (uint32_t i = 0; i < n; i++) vW(kGcPb + pbo + w++ * 4, v[i]);
        };
        m(0x21c, 1, 0x1011); m(0x298, 1, 0);                // INVALIDATE_SHADER_CACHES, INVALIDATE_SKED_CACHES
        m(0x1b00, 4, 0, kGcSemVa + 0x30, pay0, 0);
        m(0x2b4, 1, kJbQmdVa >> 8); m(0x2bc, 1, 3); m(0x110, 1, 0);
        m(0x1b00, 4, 0, kGcSemVa + 0x20, pay1, 0);
        vW(kGcGpfifo + (fJobPut & kGcGpfifoMask) * 8, kGcPbVa + pbo);
        vW(kGcGpfifo + (fJobPut & kGcGpfifoMask) * 8 + 4, w << 10);
        fJobPut = (fJobPut + 1) & kGcGpfifoMask;
        OSSynchronizeIO();
        (void)vR(kGcGpfifo);
        uint64_t k0 = nowNs();
        setupNs = k0 - s0;
        vW(kGcUserd + 0x8c, fJobPut);
        OSSynchronizeIO();
        (void)vR(kGcUserd + 0x8c);
        bool done = false, early = false;
        for (uint32_t i = 0; !done; i++) {                  // prima 2 ms a passi brevi, poi IOSleep; fault letti subito
            done = vR(kGcSem + 0x20) == pay1 && vR(kGcUserd + 0x88) == fJobPut;
            if (done) break;
            ms = (uint32_t)((nowNs() - k0) / 1000000);
            if (ms >= tmo) break;
            if (i >= 200 && (rd32(NV_PFIFO_MMU_FAULT_ID) || rd32(0x400100) || rd32(0x400108))) { early = true; break; }
            if (i < 12) IODelay(25); else IOSleep(1);
        }
        ms = (uint32_t)((nowNs() - k0) / 1000000);
        waitNs = nowNs() - k0;
        const uint64_t e1 = nowNs();
        bool err = jobErrors(t, sizeof t);
        errNs += nowNs() - e1;
        if (done) {
            uint64_t ta = (uint64_t)vR(kGcSem + 0x38) | ((uint64_t)vR(kGcSem + 0x3c) << 32);
            uint64_t tb = (uint64_t)vR(kGcSem + 0x28) | ((uint64_t)vR(kGcSem + 0x2c) << 32);
            if (vR(kGcSem + 0x30) == pay0 && tb > ta && tb - ta < 0xffffffffull) ns = (uint32_t)(tb - ta);
            else code_ = 3;
        }
        if (err || early) { code_ = 2; strK(P, "errors", t); }
        else if (!done) code_ = 1;
        if (code_ == 1 || code_ == 2) { stop = true; why = code_ == 1 ? "tempo scaduto: sessione bloccata, serve reset" : "errore GPU: sessione bloccata, serve reset"; }
        else if (code_ == 3) why = "tempi GPU incoerenti";
    }
    uint32_t guardChanged = 0;
    if (!why) {
        // A generic job owns a page immediately after its declared output.
        // It is initialized to zero by the data upload path and must remain
        // zero after the shader retires; this catches an out-of-range global
        // store without exposing arbitrary MMIO or trusting a semaphore.
        // 0.35.0: read the guard page back with one copy-engine transfer
        // (1024 uncached BAR1 reads took ~1 ms per job).
        if (guardArmed) {
            if (!cxCopy(kJbData + guardPage, kCxRamVa, 0x1000)) { code_ = 4; why = "lettura guard fallita: sessione bloccata, serve reset"; stop = true; }
            else {
                OSSynchronizeIO();
                const uint32_t *g = (const uint32_t *)h;
                for (uint32_t o = 0; o < 0x1000 / 4; o++) if (g[o] != 0) guardChanged++;
            }
        }
        putK(P, "guard-changed", guardChanged);
        if (guardChanged) { why = "job guard modificata"; ret = kIOReturnError; }
    }
    // uscita: VRAM -> RAM a blocchi (da pagina intera), solo se il lavoro è finito bene
    if (!why) {
        uint64_t u0 = nowNs();
        for (uint32_t o = 0; !why && o < oLen;) {
            uint32_t a = oOff + o, pg = a & ~0xfffu, skip = a - pg, room = kCxBytes - skip;
            uint32_t n = oLen - o < room ? oLen - o : room, whole = (skip + n + 0xfff) & ~0xfffu;
            uint64_t n3 = nowNs();
            bool cxOut = cxCopy(kJbData + pg, kCxRamVa, whole);
            uint64_t n4 = nowNs();
            cxOutNs += n4 - n3;
            if (!cxOut) { code_ = 4; why = "copia dell'uscita fallita: sessione bloccata, serve reset"; stop = true; break; }
            OSSynchronizeIO();
            if (omd) { if (omd->writeBytes(o, h + skip, n) != n) { why = "scrittura dell'uscita"; ret = kIOReturnVMError; } }
            else memcpy(outInl + o, h + skip, n);
            wrNs += nowNs() - n4;
            o += n;
        }
        outUs = (uint32_t)((nowNs() - u0) / 1000);
    }
    if (stop) { bool st = chanStop(); strK(P, "stopped", st ? "Yes" : "No"); fSession = 2; }
    if (why || code_) fCodeValid = false;                  // 0.33.0: any failure drops the code cache
    if (!why && !code_) fJobDone++;
    if (why || code_) verbose = true;
    strK(P, "result", why ? why : "ok");
    putK(P, "gpu-ns", ns); putK(P, "wait-ms", ms); putK(P, "done", fJobDone);
    vK(P, "in-us", inUs); vK(P, "out-us", outUs);
    vK(P, "in-read-us", (uint32_t)(rdNs / 1000)); vK(P, "in-sha-us", (uint32_t)(shaNs / 1000)); vK(P, "in-copy-us", (uint32_t)(cxNs / 1000));
    vK(P, "out-copy-us", (uint32_t)(cxOutNs / 1000)); vK(P, "out-write-us", (uint32_t)(wrNs / 1000));
    vK(P, "map-us", (uint32_t)(mapNs / 1000)); vK(P, "setup-us", (uint32_t)(setupNs / 1000)); vK(P, "wait-us", (uint32_t)(waitNs / 1000));
    vK(P, "version", ver);
    int ta2 = gpuTemp();
    vK(P, "temp-after", ta2 >= 0 ? (uint32_t)ta2 : 0xffffffffu);
    if (kept) fBar1 = nullptr; else OSSafeReleaseNULL(fBar1);
    fV = nullptr;
    IOFree(cb, cpLen);
    putK(P, "errchk-us", (uint32_t)(errNs / 1000));
    putK(P, "total-us", (uint32_t)((nowNs() - t0) / 1000));
    out[0] = ns; out[1] = code_; out[2] = seq; out[3] = ms;
    IOLockUnlock(fCmdLock);
    return ret;
}

void PascalGPU::grchTest(bool cp) {
    const char *P = "grch", *fail = nullptr, *stage = "precheck";
    const uint32_t nMmio = (uint32_t)(sizeof kGrMmio / sizeof kGrMmio[0]);
    bool started = false, host = false, gr = false, rlOk = false;
    const uint32_t ctxBytes = (fGrCtxSize && fGrCtxSize <= kGrCtxMax) ? fGrCtxSize : 0x62400u;
    const uint32_t ctxMap = (ctxBytes + 0xfffu) & ~0xfffu;
    char t[200];
    strK(P, "result", "in corso");
    if (cp) {
        strK(fMt ? "mt" : "cp", "result", "in corso");
        strK(fMt ? "mt" : "cp", "submit", "No");
        strK(fMt ? "mt" : "cp", "gpu-complete", "No");
        if (fMt) { strK("mt", "shader-start", "not-run"); strK("mt", "writeback", "No"); }
    }
    bool launched = false;
    uint32_t savedUserd = rd32(NV_PFIFO_USERD_BAR1);
    uint32_t eng = rd32(NV_PFIFO_ENGN_STAT), m0 = rd32(NV_PFIFO_RUNQ_MAP), m1 = rd32(NV_PFIFO_RUNQ_MAP + 4);
    uint32_t q0 = rd32(NV_PFIFO_RUNQ_STAT), q1 = rd32(NV_PFIFO_RUNQ_STAT + 4), info = rd32(NV_PFIFO_RL_INFO);
    uint32_t block = rd32(NV_PFIFO_RL_BLOCK), ctl = rd32(NV_PCCSR_CTRL + kGcChid * 8), flt = rd32(NV_PFIFO_MMU_FAULT_ID);
    uint32_t pmc = rd32(NV_PMC_ENABLE), pb = rd32(0x000204);
    snprintf(t, sizeof t, "pmc %08x 204 %08x 2640 %08x map %08x %08x stat %08x %08x info %08x block %08x ccsr %08x fault %08x",
             pmc, pb, eng, m0, m1, q0, q1, info, block, ctl, flt);
    strK(P, "precheck-regs", t);
    if (!(pmc & kGrPmc)) fail = "GR spento";
    else if ((pb & 3) != 3) fail = "PBDMA 0/1 spenti";
    else if (eng & 0xc0000000) fail = "GR occupato o in errore";
    else if (!(m0 & 1) || !(m1 & 1)) fail = "PBDMA 0/1 non servono la runlist 0";
    else if ((q0 | q1) & 0xe000) fail = "PBDMA 0/1 occupati";
    else if (info & 0x00100000) fail = "runlist in aggiornamento";
    else if (block & 1) fail = "runlist 0 bloccata";
    else if (ctl & 0x1) fail = "canale 0 già attivo";
    else if (flt) fail = "fault MMU già presente";

    if (!fail) {
        stage = "contesto";
        // gf100_gr_chan_bind: copia del golden (kGdCtx + 0x80000) nel contesto del canale (kGdCtx, VA 0x377000)
        for (uint32_t o = 0; o < ctxBytes; o += 4) vW(kGdCtx + o, vR(kGdCtx + kGdReserved + o));
        bool same = true;
        OSSynchronizeIO();
        static const struct { uint32_t off, val; } cf[] = {
            { 0xf4, 0 }, { 0xf8, 0 }, { 0x14, kGcMmioVa }, { 0x18, 0 }, { 0x1c, 1 }, { 0x20, 0 }, { 0x28, 0 }, { 0x2c, 0 } };
        for (const auto &c : cf) vW(kGdCtx + c.off, c.val);
        vW(kGdCtx + 0x10, nMmio);
        for (uint32_t i = 0; i < nMmio; i++) { vW(kGcMmio + i * 8, kGrMmio[i][0]); vW(kGcMmio + i * 8 + 4, grMmioVal(kGrMmio[i][0], kGrMmio[i][1])); }
        // tabelle: contesto e lista MMIO privilegiati, strutture del canale normali
        for (uint32_t o = 0; o < ctxMap; o += 0x1000) gdPtSet(kGdCtxVa + o, kGdCtx + o, 0x21);
        for (uint32_t o = ctxMap; o < 0xf0000; o += 0x1000) gdPtSet(kGdCtxVa + o, 0, 0);
        gdPtSet(kGcMmioVa, kGcMmio, 0x21);
        // Proven 0.22 Lenovo path: GPU-readable GPFIFO/pushbuffer pages are
        // read-only + privileged (0x41).  Plain RW (0x01) stalls at GR kick.
        for (uint32_t o = 0; o < kGcGpfifoBytes; o += 4) vW(kGcGpfifo + o, 0);
        // 0.46.0 (v7.0): explicitly zero relocated USERD (16 KiB) and ping-pong Runlist 0 (8 KiB)
        if (fBar1->getLength() < kGcBar1Min) fail = "BAR1 troppo piccola per USERD/RL";
        else for (uint32_t o = 0; o < 0x6000; o += 4) vW(kGcUserd + o, 0);
        for (uint32_t o = 0; o < kGcGpfifoBytes; o += 0x1000) gdPtSet(kGcGpfifoVa + o, kGcGpfifo + o, 0x41);
        gdPtSet(kGcPbVa, kGcPb, 0x41);
        gdPtSet(kGcSemVa, kGcSem, 1);
        if (cp) { if (fBar1->getLength() < (fOpening ? kJbEnd : kCpEnd)) fail = "BAR1 troppo piccola"; else { cpMem(); if (fOpening) jobMem(); } }
        // istanza: RAMFC (gk104_chan_ramfc_write) e contesto
        static const struct { uint32_t off, val; } ramfc[] = {
            { 0x08, kGcUserd }, { 0x0c, 0 }, { 0x10, 0x0000face }, { 0x30, 0xfffff902 },
            { 0x48, kGcGpfifoVa }, { 0x4c, kGcGpfifoOrder << 16 }, { 0x84, 0x20400000 }, { 0x94, 0x30000fff },
            { 0x9c, 0x00000100 }, { 0xac, 0x0000001f }, { 0xb8, 0xf8000000 }, { 0xe4, 0 },
            { 0xe8, kGcChid }, { 0xf8, 0x10003080 }, { 0xfc, 0x10000010 } };
        for (const auto &r : ramfc) vW(kGdInst + r.off, r.val);
        vW(kGdInst + 0x210, kGdCtxVa | 4); vW(kGdInst + 0x214, 0);
        vW(kGcRl + 0x0, (1u << 26) | (128u << 18) | (3u << 14) | 0x2000u | kGcTsg);
        vW(kGcRl + 0x4, 0);
        vW(kGcRl + 0x8, kGcChid);
        vW(kGcRl + 0xc, kGdInst >> 12);
        // pushbuffer
        const uint32_t a[] = { pbHdr(0, 0x010, 4), 0, kGcSemVa, kGcPay0, 0x2u };        // semaforo dell'host, 16 byte
        for (uint32_t i = 0; i < 5; i++) vW(kGcPb + i * 4, a[i]);
        const uint32_t b[] = { pbHdr(kGcSubc, 0x000, 1), kGcClass, pbHdr(kGcSubc, 0x100, 1), 0, pbHdr(kGcSubc, 0x110, 1), 0,
                               pbHdr(kGcSubc, 0x1b00, 4), 0, kGcSemVa + 0x10, kGcPay1, 0 };
        uint32_t wb = 11;
        if (cp) {       // ANALISI_29 §5: configurazione della classe compute, poi semaforo GR
            wb = 0;
            auto m = [&](uint32_t mthd, uint32_t n, uint32_t v0, uint32_t v1 = 0, uint32_t v2 = 0, uint32_t v3 = 0) {
                const uint32_t v[4] = { v0, v1, v2, v3 };
                vW(kGcPb + 0x100 + wb++ * 4, pbHdr(kGcSubc, mthd, n));
                for (uint32_t i = 0; i < n; i++) vW(kGcPb + 0x100 + wb++ * 4, v[i]);
            };
            m(0x000, 1, kGcClass);
            m(0x790, 2, 0, kCpSlmVa);                       // SET_SHADER_LOCAL_MEMORY_A/B
            m(0x2e4, 3, 0, 0x20000, 0xff);                  // NON_THROTTLED_A/B/C
            m(0x2f0, 3, 0, 0x20000, 0xff);                  // THROTTLED_A/B/C
            m(0x77c, 1, 0xff000000);                        // LOCAL_MEMORY_WINDOW
            m(0x214, 1, 0xfe000000);                        // SHARED_MEMORY_WINDOW
            // The Lenovo hardware run proves that the QMD program offset is
            // relative to the shader-heap base for this reconstructed image.
            // Keep the same value that produced a clean GR launch; the direct
            // kCpCodeVa variant is retained only as a rejected experiment.
            m(0x1608, 2, 0, fOpening ? kJbCodeVa : kCpShaderHeapVa);
            m(0x310, 1, 0x400);                             // SET_SPA_VERSION
            m(0x21c, 1, 0x1011);                            // INVALIDATE_SHADER_CACHES
            m(0x298, 1, 0);                                 // INVALIDATE_SKED_CACHES
            m(0x110, 1, 0);                                 // WAIT_FOR_IDLE
            m(0x1b00, 4, 0, kGcSemVa + 0x10, kGcPay1, 0);
            uint32_t first = wb;
            wb = 0x40;                                      // terzo segmento a +0x100 + 0x100
            if (fMt) m(0x1b00, 4, 0, kGcSemVa + 0x30, kGcPay3, 0);      // istante subito prima del lancio
            m(0x2b4, 1, kCpQmdVa >> 8);                     // SEND_PCAS_A
            m(0x2bc, 1, 3);                                 // SEND_SIGNALING_PCAS_B: INVALIDATE | SCHEDULE
            m(0x110, 1, 0);
            m(0x1b00, 4, 0, kGcSemVa + 0x20, kGcPay2, 0);
            uint32_t third = wb - 0x40;
            if (first > 0x40) fail = "segmento troppo lungo";
            vW(kGcGpfifo + 16, kGcPbVa + 0x200); vW(kGcGpfifo + 20, third << 10);
            wb = first;
        } else for (uint32_t i = 0; i < 11; i++) vW(kGcPb + 0x100 + i * 4, b[i]);
        vW(kGcGpfifo + 0, kGcPbVa);         vW(kGcGpfifo + 4, 5u << 10);
        vW(kGcGpfifo + 8, kGcPbVa + 0x100); vW(kGcGpfifo + 12, wb << 10);
        OSSynchronizeIO();
        for (uint32_t i = 0; i < nMmio && same; i++) same = vR(kGcMmio + i * 8) == kGrMmio[i][0] && vR(kGcMmio + i * 8 + 4) == grMmioVal(kGrMmio[i][0], kGrMmio[i][1]);
        same = same && vR(kGdCtx + 0x10) == nMmio && vR(kGdCtx + 0x14) == kGcMmioVa && vR(kGdInst + 0x210) == 0x377004 &&
               vR(kGdInst + 0x200) == (kGdPd3 | (1u << 10) | (1u << 11)) && vR(kGcPb + 0x100 + 4) == kGcClass &&
               gdPtGet(kGdCtxVa) == ((kGdCtx >> 4) | 0x21);
        for (uint32_t o = 0x40; o < ctxBytes && same; o += 4)                         // oltre i campi riscritti
            if (o != 0xf4 && o != 0xf8 && vR(kGdCtx + o) != vR(kGdCtx + kGdReserved + o)) same = false;
        if (cp && !fail) same = same && cpMemOk();
        strK(P, "memory-verify", same ? "Yes" : "No");
        if (!same && !fail) fail = "strutture rilette diverse";
        waitReg(NV_MMU_CTRL, 0x00ff0000, true, 2000);
        wr32(NV_MMU_INV_PDB, (kGdPd3 >> 12) << 4);
        wr32(NV_MMU_INV_PDB_HI, 0);
        wr32(NV_MMU_INV_TRIGGER, 0x80000001);
        if (!fail && !waitReg(NV_MMU_CTRL, 0x00008000, true, 2000)) fail = "invalidazione TLB non finita";
    }
    if (!fail) {
        stage = "runlist";
        wr32(NV_PFIFO_USERD_BAR1, 0x10000000u | (kGcUserd >> 12));
        for (uint32_t q = 0; q < 2; q++) {
            mask32(NV_PPBDMA_13C + q * 0x2000, 0x10000100, 0);
            wr32(NV_PPBDMA_INTR + q * 0x2000, 0xffffffff);
        }
        started = true;
        mask32(NV_PCCSR_CTRL + kGcChid * 8, 0x000f0000, kGcRunl << 16);
        wr32(NV_PCCSR_INST + kGcChid * 8, 0x80000000u | (kGdInst >> 12));
        mask32(NV_PCCSR_CTRL + kGcChid * 8, 0x400, 0x400);
        wr32(NV_PFIFO_RL_BASE, kGcRl >> 12);
        wr32(NV_PFIFO_RL_SUBMIT, (kGcRunl << 20) | 2);
        rlOk = waitReg(NV_PFIFO_RL_INFO + kGcRunl * 8, 0x00100000, false, 100000);
        putK(P, "runlist-info", rd32(NV_PFIFO_RL_INFO));
        if (!rlOk) fail = "runlist non accettata";
    }
    auto kick = [&](uint32_t put, uint32_t sem, uint32_t pay, const char *name) -> bool {
        uint64_t k0 = nowNs(); bool ok = false;
        vW(kGcUserd + 0x8c, put);
        OSSynchronizeIO();
        (void)vR(kGcUserd + 0x8c);
        for (uint32_t i = 0; i < 200000 && !ok; i++) {
            ok = vR(kGcUserd + 0x88) == put && vR(sem) == pay;
            if (!ok) IODelay(10);
        }
        putK(P, name, (uint32_t)((nowNs() - k0) / 1000));
        return ok;
    };
    if (!fail) {
        stage = "kick host";
        host = kick(1, kGcSem, kGcPay0, "host-us");
        if (!host) fail = "canale fermo (nessun semaforo dell'host)";
    }
    if (!fail) {
        stage = "kick GR";
        gr = kick(2, kGcSem + 0x10, kGcPay1, "gr-us");
        if (!gr) fail = "il motore GR non ha scritto il semaforo";
    }
    if (!fail && cp && !fOpening) {
        stage = "kick lancio";
        launched = kick(3, kGcSem + 0x20, kGcPay2, "launch-us");
        if (cp) {
            strK(fMt ? "mt" : "cp", "submit", launched ? "Yes" : "No");
            putK(fMt ? "mt" : "cp", "submit-put", 3);
            strK(fMt ? "mt" : "cp", "gpu-complete", launched ? "Yes (sem2/WAIT_FOR_IDLE)" : "No");
        }
        if (!launched) fail = "nessun semaforo dopo il lancio";
    }
    if (!fail && cp && !fOpening && fMt && launched) {
        // SEND_PCAS/SCHEDULE acknowledges submission before all 256 workgroups
        // necessarily retire.  On Lenovo the previous immediate read raced
        // the shader and reported 16384 untouched words despite a clean GR
        // launch.  Wait only on the mapped result page; timeout remains
        // fail-closed and does not expose arbitrary MMIO.
        uint64_t t0 = nowNs();
        bool changed = false;
        while (nowNs() - t0 < 2000000000ull) {
            for (uint32_t i = 0; i < 16; i++) {
                if (vR(kMtPaR + i * 4) != kCpFill) { changed = true; break; }
            }
            if (changed) break;
            IODelay(50);
        }
        putK("mt", "wait-us", (uint32_t)((nowNs() - t0) / 1000));
        if (!changed) {
            strK("mt", "wait-result", "timeout");
            strK("mt", "shader-start", "not-observed");
            strK("mt", "writeback", "No");
        } else {
            strK("mt", "wait-result", "first output observed");
            strK("mt", "shader-start", "Yes (result page changed)");
            strK("mt", "writeback", "Yes");
        }
    }
    if (cp && !fOpening) cpReport(fail, stage, launched);
    // diagnosi prima di smontare
    snprintf(t, sizeof t, "gp-get %u sem0 %08x sem1 %08x sem2 %08x ts0 %08x%08x ts1 %08x%08x", vR(kGcUserd + 0x88), vR(kGcSem), vR(kGcSem + 0x10), vR(kGcSem + 0x20),
             vR(kGcSem + 0xc), vR(kGcSem + 0x8), vR(kGcSem + 0x1c), vR(kGcSem + 0x18));
    strK(P, "semaphores", t);
    snprintf(t, sizeof t, "2100 %08x 2640 %08x 259c %08x ccsr %08x %08x stat %08x %08x 108 %08x %08x info %08x",
             rd32(NV_PFIFO_INTR), rd32(NV_PFIFO_ENGN_STAT), rd32(NV_PFIFO_MMU_FAULT_ID), rd32(NV_PCCSR_INST), rd32(NV_PCCSR_CTRL),
             rd32(NV_PFIFO_RUNQ_STAT), rd32(NV_PFIFO_RUNQ_STAT + 4), rd32(NV_PPBDMA_INTR), rd32(NV_PPBDMA_INTR + 0x2000), rd32(NV_PFIFO_RL_INFO));
    strK(P, "fifo-state", t);
    snprintf(t, sizeof t, "400100 %08x 400108 %08x 400700 %08x 409c18 %08x 409800 %08x 409804 %08x 409b00 %08x 409b04 %08x 407020 %08x",
             rd32(0x400100), rd32(0x400108), rd32(0x400700), rd32(0x409c18), rd32(0x409800), rd32(0x409804), rd32(0x409b00), rd32(0x409b04), rd32(0x407020));
    strK(P, "gr-state", t);
    snprintf(t, sizeof t, "c0 %08x c4 %08x 120 %08x | c0 %08x c4 %08x 120 %08x | 400704 %08x 400708 %08x 400110 %08x",
             rd32(0x0400c0), rd32(0x0400c4), rd32(0x040120), rd32(0x0420c0), rd32(0x0420c4), rd32(0x042120),
             rd32(0x400704), rd32(0x400708), rd32(0x400110));
    strK(P, "pbdma-state", t);
    uint32_t f2 = rd32(NV_PFIFO_MMU_FAULT_ID);
    if (f2) {
        uint32_t u = (uint32_t)__builtin_ctz(f2), fb = NV_PFIFO_FAULT_INFO + u * 0x10;
        snprintf(t, sizeof t, "unita %u inst %08x va %08x%08x tipo %08x", u, rd32(fb), rd32(fb + 8), rd32(fb + 4), rd32(fb + 0xc));
        strK(P, "fault-info", t);
    } else strK(P, "fault-info", "nessuno");
    fSavedUserd = savedUserd;
    const char *cx = (started && fOpening && !fail) ? cxOpen() : nullptr;       // 0.26.0: canale di copia
    if (fOpening && started && !fail) strK(P, "copy-channel", cx ? cx : "ok");
    if (started && fOpening && !fail && !cx) {              // 0.24.0: il canale resta attivo per i lavori
        fSession = 1; fJobPut = 2; fJobDone = 0; fCodeValid = false;
        OSSafeReleaseNULL(fJobMap);
        fJobMap = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress1, kIOMapInhibitCache);
        if (fJobMap && fJobMap->getLength() < kJbEnd) OSSafeReleaseNULL(fJobMap);
        strK(P, "job-map", fJobMap ? "una volta per la sessione" : "per lavoro (mappa non riuscita)");
        strK(P, "stopped", "No (sessione aperta)");
    } else if (started) {
        strK(P, "stopped", chanStop() ? "Yes" : "No");
        putK(P, "engn-after", rd32(NV_PFIFO_ENGN_STAT));
    }
    strK(P, "stage", stage);
    strK(P, "host-ok", host ? "Yes" : "No"); strK(P, "gr-ok", gr ? "Yes" : "No");
    const char *r = fail ? fail : cp ? "canale e lancio riusciti (vedi PS-cp-result)" : "il motore GR ha eseguito un comando compute";
    strK(P, "result", r);
    PSLOG("grch: %s (%s)", r, stage);
}

// ===== 0.13.0 (ANALISI_14, fase 1): comandi da pascalctl attraverso un user client =====
// Le prove sono le stesse dell'avvio: runCommand imposta fCmdFlag e le richiama. Solo root, un client, una
// prova per volta. Selettori: 0 status, 1 test <id>.
static const struct { uint32_t id; const char *flag; bool bar1; } kCmds[] = {
    { 1, "-ppostwr", true }, { 2, "-ppostcmd", true }, { 3, "-ppostce", true }, { 4, "-ppostq", true },
    { 5, "-ppostsys", true }, { 6, "-ppostgr", false }, { 7, "-ppostscrub", false }, { 8, "-ppostacr", true },
    { 9, "-ppostacrpio", true }, { 10, "-ppostfecs", true }, { 11, "-ppostgolden", true }, { 12, "-ppostgrch", true }, { 13, "-ppostcp", true }, { 14, "-ppostmt", true }, { 15, "-ppostcpopen", true },
    { 16, "-ppostpmudry", true },   // 0.31.0 (ANALISI_43): prova a vuoto del bootstrap del PMU (falcon id 0) via ACR
    { 17, "-ppostmt1", true }, { 18, "-ppostmt32", true }, { 19, "-ppostmt64", true },
    { 20, "-ppostmt128", true }, { 21, "-ppostmt256", true }, { 22, "-ppostmt1024", true },
    { 23, "-ppostmt16384", true }, { 24, "-ppostmt-minwrite", true }, { 25, "-ppostmt-index", true },
    { 26, "-ppostmt-read", true },
};

bool PascalGPU::testEnabled(const char *flag) const {
    return bootFlag(flag) || (fCmdFlag && strcmp(fCmdFlag, flag) == 0);
}

IOReturn PascalGPU::runCommand(uint32_t id, uint64_t *seqOut) {
    const char *flag = nullptr; bool bar1 = false;
    for (const auto &c : kCmds) if (c.id == id) { flag = c.flag; bar1 = c.bar1; }
    if (!flag) return kIOReturnBadArgument;
    if (fSession) return kIOReturnBusy;                     // 0.24.0: prima cp-chiudi (o reset se bloccata)
    // 0.42.0 review: a session opens only through cpOpen (generation bump, native state invalidated)
    if (id == 15 && !fCpOpening) return kIOReturnNotPermitted;
    if (!fCmdLock || !IOLockTryLock(fCmdLock)) return kIOReturnBusy;
    if (fSession) { IOLockUnlock(fCmdLock); return kIOReturnBusy; }   // re-checked under the lock
    IOReturn ret = kIOReturnSuccess;
    if (fGone || !fMmio || ((rd32(NV_PMC_BOOT_0) >> 20) & 0x1FF) != 0x137) ret = kIOReturnNotReady;   // GPU sparita o non GP107
    else if (!(rd32(NV_DEVINIT_STATUS) & 0x2)) ret = kIOReturnNotReady;                       // POST non fatto
    else {
        fCmdFlag = flag;
        fCmdSeq++;
        put32("PS-ctl-seq", fCmdSeq);
        setProperty("PS-ctl-last", flag);
        PSLOG("pascalctl: comando %u (%s), sequenza %u", id, flag, fCmdSeq);
        if (bar1) probeBar1();          // rimappa BAR1, confronto 6 campioni, poi la prova richiesta
        else if (id == 6) grRecon();
        else scrubTest();
        fCmdFlag = nullptr;
    }
    if (seqOut) *seqOut = fCmdSeq;
    IOLockUnlock(fCmdLock);
    return ret;
}

void PascalGPU::status(uint64_t out[5]) {
    out[0] = 0x001d00;                                       // versione 0.29.0
    out[1] = fMmio ? ((rd32(NV_DEVINIT_STATUS) >> 1) & 1) : 0;
    out[2] = fMmio ? rd32(NV_PMC_ENABLE) : 0xFFFFFFFFu;
    out[3] = fCmdSeq;
    out[4] = fCmdFlag ? 1 : 0;
}

void PascalGPU::status7(uint64_t out[7]) {
    status(out);
    out[5] = fwMask();
    out[6] = fResetCount | (fGone ? 0x80000000ull : 0);
}

// 0.42.0: up to kNvMaxUserClients at once (was one); native state is per client (nvOpenCtx)
bool PascalGPU::claimClient() {
    for (;;) {
        SInt32 n = fClientOpen;
        if (n >= (SInt32)kNvMaxUserClients) return false;
        if (OSCompareAndSwap((UInt32)n, (UInt32)(n + 1), (volatile UInt32 *)&fClientOpen)) return true;
    }
}
void PascalGPU::releaseClient() { OSDecrementAtomic(&fClientOpen); }

// 0.30.0 (ANALISI_36 D): sola lettura dei registri, solo in queste zone [lo, hi). Le porte IMEM/DMEM del PMU (0x10a180-0x10a1ff)
// sono escluse perché la lettura sposta il loro puntatore interno.
struct RegZone { uint32_t lo, hi; };
static const RegZone kRegZones[] = {
    { 0x000000, 0x001000 },     // PMC: identità e abilitazioni
    { 0x009000, 0x00a000 },     // PTIMER
    { 0x00d000, 0x00f000 },     // GPIO / PMGR (PWM)
    { 0x020000, 0x021000 },     // PTHERM: temperatura, PWM della tensione
    { 0x10a000, 0x10a180 },     // PMU: stato, mailbox
    { 0x10a200, 0x10b000 },     // PMU: sicurezza (SCTL), reset
    { 0x120000, 0x121000 },     // anello PRIV: stato degli errori
    { 0x132000, 0x138000 },     // PTRIM: PLL, divisori, contatori delle frequenze
};

IOReturn PascalGPU::regRead(uint32_t off, uint32_t n, uint32_t *out) {
    if (!out || (off & 3) || n == 0 || n > 1024) return kIOReturnBadArgument;
    uint64_t end = (uint64_t)off + 4ull * n;
    bool ok = false;
    for (const RegZone &z : kRegZones) if (off >= z.lo && end <= z.hi) { ok = true; break; }
    if (!ok) return kIOReturnNotPermitted;
    if (!fMmio || fGone) return kIOReturnNotAttached;
    if (!fCmdLock || !IOLockTryLock(fCmdLock)) return kIOReturnBusy;   // non durante un reset o un lavoro
    for (uint32_t i = 0; i < n; i++) out[i] = rd32(off + 4 * i);
    IOLockUnlock(fCmdLock);
    return kIOReturnSuccess;
}

// ===== 0.40.0 (P4): native GPU VM + user pushbuffers on the GR channel =====
// Isolation: the GR channel is non-privileged (RAMFC 0xe4 = 0); context, ctx-switch list are privileged
// PTEs and GPFIFO/kernel PB are read-only. User BOs are pinned system memory mapped only in
// [kNvVaLo, kNvVaHi) through PD0/PT tables from a VRAM pool that no VMM maps. Every entry point is
// fail-closed: arguments are validated before the GPU is touched and any GPU fault blocks the session.
struct NvSeg { uint64_t va; uint32_t ndw, flags; };
static_assert(sizeof(NvSeg) == 16, "push-submit ABI");

static uint32_t pdeTable(uint32_t lo) { return (lo & 2) ? (lo & ~0xfu) << 4 : 0; }

bool PascalGPU::nvTables() {
    if (fNvBo && fNvMap) return true;
    NvBo *b = (NvBo *)IOMalloc(kNvBoSlots * sizeof(NvBo));
    NvMap *m = (NvMap *)IOMalloc(kNvMapSlots * sizeof(NvMap));
    if (!b || !m) {                                         // all or nothing: callers test fNvBo alone
        if (b) IOFree(b, kNvBoSlots * sizeof(NvBo));
        if (m) IOFree(m, kNvMapSlots * sizeof(NvMap));
        return false;
    }
    bzero(b, kNvBoSlots * sizeof(NvBo)); bzero(m, kNvMapSlots * sizeof(NvMap));
    fNvBo = b; fNvMap = m;
    return true;
}

// 0.46.0 (v7.0): configurable hardware GR channel count (boot-arg pga_hwch=1..16; default 16).
// 1 = legacy single shared GR channel; 2 = WindowServer ChID 0 + Apps ChID 2; 16 = full dynamic Per-Client pool.
static uint32_t gPgaHwCh = 16;

void PascalGPU::nvChanInitLayout() {
    NvChan &c0 = fNvCh[0];
    c0.chid = kGcChid; c0.tsg = kGcTsg;
    c0.inst = kGdInst; c0.pd3 = kGdPd3; c0.pd2 = kGdPd2; c0.pd1 = kGdPd1; c0.pd0 = kGdPd0; c0.pt = kGdPt;
    c0.pb = kGcPb; c0.sem = kGcSem; c0.pool = kGdPool; c0.attrib = kGdAttrib; c0.ctx = kGdCtx; c0.gpfifo = kGcGpfifo;
    c0.userd = kGcUserd + kGcChid * 0x200u;
    for (uint32_t i = 1; i < kNvMaxHwCh; i++) {
        NvChan &ch = fNvCh[i];
        const uint32_t base = kNvChBase + (i - 1u) * kNvChStride;
        ch.chid = i + 1u;                                   // skip chid 1 (kCxChid = LCE2 copy engine)
        ch.tsg  = i + 1u;
        ch.inst   = base + 0x000000u;
        ch.pd3    = base + 0x001000u;
        ch.pd2    = base + 0x002000u;
        ch.pd1    = base + 0x003000u;
        ch.pd0    = base + 0x004000u;
        ch.pt     = base + 0x005000u;                       // 3 * 4 KiB PTs (VA 0x0..0x5FFFFF)
        ch.pb     = base + 0x008000u;
        ch.sem    = base + 0x009000u;
        ch.pool   = base + 0x010000u;                       // 128 KiB (0x20000)
        ch.attrib = base + 0x030000u;                       // 1180 KiB (0x127000)
        ch.ctx    = base + 0x160000u;                       // 448 KiB (0x70000) for 6-SM live FECS ctx
        ch.gpfifo = base + 0x1D0000u;                       // 128 KiB (0x20000)
        ch.userd  = kGcUserd + ch.chid * 0x200u;
    }
}

void PascalGPU::nvChanPtSet(uint32_t ptBase, uint32_t va, uint32_t pa, uint32_t flags) {
    ptSet(ptBase + ((va >> 21) & 3u) * 0x1000u, (va >> 12) & 0x1ffu, pa, flags);
}

bool PascalGPU::nvRunlistCommit() {
    // Double-buffered ping-pong Runlist 0 (kGcRl / kGcRl1): never overwrite the live buffer PFIFO is reading.
    fNvRlCur ^= 1u;
    const uint32_t rl = fNvRlCur ? kGcRl1 : kGcRl;
    uint32_t active = 0;
    for (uint32_t i = 0; i < kNvMaxHwCh; i++) {
        if (!fNvCh[i].hwUp) continue;
        const uint32_t off = active * 16u;
        vW(rl + off + 0x0u, (1u << 26) | (128u << 18) | (3u << 14) | 0x2000u | fNvCh[i].tsg);
        vW(rl + off + 0x4u, 0);
        vW(rl + off + 0x8u, fNvCh[i].chid);
        vW(rl + off + 0xcu, fNvCh[i].inst >> 12);
        active++;
    }
    OSSynchronizeIO();
    (void)vR(rl);
    wr32(NV_PFIFO_RL_BASE, rl >> 12);
    wr32(NV_PFIFO_RL_SUBMIT, (kGcRunl << 20) | (active * 2u));
    const bool ok = waitReg(NV_PFIFO_RL_INFO + kGcRunl * 8, 0x00100000, false, 100000);
    if (ok) {
        fNvHwChActive = active;
        putK("nv", "hw-channels-active", active);
    }
    return ok;
}

bool PascalGPU::nvChanEnsureHw(uint32_t chIdx) {
    if (chIdx >= kNvMaxHwCh) return false;
    NvChan &ch = fNvCh[chIdx];
    if (ch.hwUp) return true;
    if (chIdx == 0) return false;                           // ch 0 is brought up by grchTest()
    const uint32_t nMmio = (uint32_t)(sizeof kGrMmio / sizeof kGrMmio[0]);
    // 1. Zero control tables, PB, Sem, Pool, Attrib, GPFIFO, USERD
    for (uint32_t o = 0; o < 0xA000u; o += 4) vW(ch.inst + o, 0);
    for (uint32_t o = 0; o < 0x20000u; o += 4) vW(ch.pool + o, 0);
    for (uint32_t o = 0; o < 0x127000u; o += 4) vW(ch.attrib + o, 0);
    for (uint32_t o = 0; o < kGcGpfifoBytes; o += 4) vW(ch.gpfifo + o, 0);
    for (uint32_t o = 0; o < 0x200u; o += 4) vW(ch.userd + o, 0);
    // 2. Build private VMM root (PD3 -> PD2 -> PD1 -> PD0 -> 3 kernel PTs)
    vW(ch.pd3, gp100Pde(ch.pd2));
    vW(ch.pd2, gp100Pde(ch.pd1));
    vW(ch.pd1, gp100Pde(ch.pd0));
    for (uint32_t i = 0; i < 3; i++) vW(ch.pd0 + i * 16u + 8u, gp100Pde(ch.pt + i * 0x1000u));
    // 3. Clone FECS golden GR context (live FECS size, <= 0x70000) and patch MMIO list header (same as grchTest)
    const uint32_t chanCtxBytes = (fGrCtxSize && fGrCtxSize <= kGrCtxMax) ? fGrCtxSize : 0x62400u;
    for (uint32_t o = 0; o < chanCtxBytes; o += 4) vW(ch.ctx + o, vR(kGdCtx + kGdReserved + o));
    for (uint32_t o = chanCtxBytes; o < kGrCtxMax; o += 4) vW(ch.ctx + o, 0);
    static const struct { uint32_t off, val; } cf[] = {
        { 0xf4, 0 }, { 0xf8, 0 }, { 0x14, kGcMmioVa }, { 0x18, 0 }, { 0x1c, 1 }, { 0x20, 0 }, { 0x28, 0 }, { 0x2c, 0 } };
    for (const auto &c : cf) vW(ch.ctx + c.off, c.val);
    vW(ch.ctx + 0x10u, nMmio);
    // 4. Map shared RO bundle/MMIO + per-channel pool/attrib/ctx/GPFIFO/PB/Sem
    for (uint32_t o = 0; o < 0x3000u; o += 0x1000u) nvChanPtSet(ch.pt, 0x016000u + o, kGdBundle + o, 0x21u);
    nvChanPtSet(ch.pt, kGcMmioVa, kGcMmio, 0x21u);
    for (uint32_t o = 0; o < 0x20000u; o += 0x1000u) nvChanPtSet(ch.pt, 0x230000u + o, ch.pool + o, 0x21u);
    for (uint32_t o = 0; o < 0x127000u; o += 0x1000u) nvChanPtSet(ch.pt, 0x250000u + o, ch.attrib + o, 0x21u);
    for (uint32_t o = 0; o < kGrCtxMax; o += 0x1000u) nvChanPtSet(ch.pt, kGdCtxVa + o, ch.ctx + o, 0x21u);
    for (uint32_t o = 0; o < kGcGpfifoBytes; o += 0x1000u) nvChanPtSet(ch.pt, kGcGpfifoVa + o, ch.gpfifo + o, 0x41u);
    nvChanPtSet(ch.pt, kGcPbVa, ch.pb, 0x41u);
    nvChanPtSet(ch.pt, kGcSemVa, ch.sem, 0x01u);
    // 5. Populate INST_BLK (VMM PDB + GR ctx + RAMFC)
    vW(ch.inst + 0x200u, ch.pd3 | (1u << 10) | (1u << 11));
    vW(ch.inst + 0x204u, 0);
    vW(ch.inst + 0x208u, 0xffffffffu);
    vW(ch.inst + 0x20cu, 0x0001ffffu);
    vW(ch.inst + 0x210u, kGdCtxVa | 4u);
    vW(ch.inst + 0x214u, 0);
    const struct { uint32_t off, val; } ramfc[] = {
        { 0x08, ch.userd }, { 0x0c, 0 }, { 0x10, 0x0000face }, { 0x30, 0xfffff902 },
        { 0x48, kGcGpfifoVa }, { 0x4c, kGcGpfifoOrder << 16 }, { 0x84, 0x20400000 }, { 0x94, 0x30000fff },
        { 0x9c, 0x00000100 }, { 0xac, 0x0000001f }, { 0xb8, 0xf8000000 }, { 0xe4, 0 },
        { 0xe8, ch.chid }, { 0xf8, 0x10003080 }, { 0xfc, 0x10000010 } };
    for (const auto &r : ramfc) vW(ch.inst + r.off, r.val);
    OSSynchronizeIO();
    if (!nvTlb(ch.pd3)) return false;
    // 6. Bind CCSR, commit ping-pong Runlist 0, and enable channel
    mask32(NV_PCCSR_CTRL + ch.chid * 8u, 0x000f0000u, kGcRunl << 16);
    wr32(NV_PCCSR_INST + ch.chid * 8u, 0x80000000u | (ch.inst >> 12));
    ch.hwUp = true;
    ch.put = 0; ch.seq = 0; ch.cur = 0; ch.stateCtx = 0; ch.hold = 0;
    ch.holdStartNs = 0; ch.holdIdleNs = 0; ch.stallNs = 0; ch.stallLastNs = 0;
    if (!nvRunlistCommit()) {
        wr32(NV_PCCSR_INST + ch.chid * 8u, 0);
        ch.hwUp = false;
        return false;
    }
    mask32(NV_PCCSR_CTRL + ch.chid * 8u, 0x400u, 0x400u);
    PSLOG("nv: brought up HW GR channel slot %u (chid=%u tsg=%u inst=0x%08x pd3=0x%08x)",
          chIdx, ch.chid, ch.tsg, ch.inst, ch.pd3);
    return true;
}

// bindings belong to one open session: after a close/reset/reopen goldenMem has wiped PD1 and the
// channel was stopped (VRAM may have been power-cycled), so every client's tables and mappings are
// forgotten (call with fV valid). The fence sequence continues from the value in memory, so a stale
// fence can never look newer than the next submit.
void PascalGPU::nvSync() {
    if (fNvGen == fOpenGen) return;
    // 0.42.0 review: a client can outlive a session change now; with no channel that may still run old
    // PTEs (fNvMayUse clear) its BOs are no longer GPU-reachable, so freeing them must not quarantine them
    if (!fNvMayUse) for (uint32_t i = 0; i < kNvBoSlots; i++) fNvBo[i].bound = false;
    for (uint32_t i = 0; i < kNvMapSlots; i++) { fNvMap[i].used = false; fNvMap[i].prevCid = -1; fNvMap[i].nextCid = -1; }
    fNvMapHi = 0;
    for (uint32_t i = 0; i < kNvBoSlots; i++) fNvBo[i].maps = 0;
    for (uint32_t c = 1; c <= kNvClients; c++) { fNvCtx[c].mapHead = -1; bzero(fNvCtx[c].pd0, sizeof fNvCtx[c].pd0); }
    bzero(fNvPoolUsed, sizeof fNvPoolUsed);
    nvChanInitLayout();
    for (uint32_t i = 0; i < kNvMaxHwCh; i++) {
        fNvCh[i].hwUp = (i == 0);
        fNvCh[i].put = (i == 0) ? fJobPut : 0;
        fNvCh[i].seq = (i == 0) ? vR(kGcSem + kNvSemOff) : 0;
        fNvCh[i].cur = 0; fNvCh[i].stateCtx = 0; fNvCh[i].hold = 0;
        fNvCh[i].holdStartNs = 0; fNvCh[i].holdIdleNs = 0; fNvCh[i].stallNs = 0; fNvCh[i].stallLastNs = 0;
    }
    fNvRlCur = 0; fNvHwChActive = 1; fNvSwitchCount = 0;
    putK("nv", "hw-channels-active", 1);
    fNvCur = 0; fNvStateCtx = 0; fNvHold = 0; fNvStallNs = 0; fNvHoldIdleNs = 0;
    fNvSeq = fNvCh[0].seq;
    fNvGen = fOpenGen;
}

bool PascalGPU::nvVram() {
    if (fSession != 1 || fGone || !fMmio || !fJobMap || fJobMap->getLength() < kGcBar1Min) return false;
    fV = (volatile uint32_t *)fJobMap->getVirtualAddress();
    return true;
}

void PascalGPU::nvFail(const char *why) {
    char t[400]; t[0] = 0;
    jobErrors(t, sizeof t);
    strK("nv", "errors", t); strK("nv", "result", why);
    uint32_t faultChid = 0xffffffffu, faultCid = fNvCur;
    uint32_t flt = rd32(NV_PFIFO_MMU_FAULT_ID);
    if (flt) {
        uint32_t u = (uint32_t)__builtin_ctz(flt);
        uint32_t instPage = rd32(NV_PFIFO_FAULT_INFO + u * 0x10u) & 0x0fffffffu;
        for (uint32_t i = 0; i < kNvMaxHwCh; i++) {
            if (fNvCh[i].hwUp && (fNvCh[i].inst >> 12) == instPage) {
                faultChid = fNvCh[i].chid;
                if (fNvCh[i].cur) faultCid = fNvCh[i].cur;
                break;
            }
        }
    }
    if (faultCid && faultCid <= kNvClients) {
        fNvCtx[faultCid].state = kNvCtxFaulted;
        fNvCtx[faultCid].faultCount++;
    }
    fNvFaultCount++;
    putK("nv", "fault-ctx", faultCid);
    putK("nv", "fault-chid", faultChid);
    putK("nv", "fault-count", fNvFaultCount);
    // Unconditional failure-time PGRAPH/FE/PBDMA trap snapshot before chanStop()
    {
        const uint32_t r100 = rd32(0x400100u), r700 = rd32(0x400700u), r704 = rd32(0x400704u);
        const uint32_t r708 = rd32(0x400708u), r70c = rd32(0x40070cu);
        const uint32_t subc = (r704 >> 16) & 7u, mthd = r704 & 0x3ffcu;
        const uint32_t cls  = rd32(0x404200u + subc * 4u);
        const uint32_t obj0 = rd32(0x404200u), obj1 = rd32(0x404204u);
        const uint32_t pb0  = rd32(NV_PPBDMA_INTR), pbm0 = rd32(0x0400c0u), pbd0 = rd32(0x0400c4u);
        char tr[256];
        snprintf(tr, sizeof tr,
                 "400100=%08x 400700=%08x 400704=%08x 400708=%08x 40070c=%08x subc=%u mthd=0x%04x cls=0x%04x obj0=0x%04x obj1=0x%04x pb0=%08x pbm0=%08x pbd0=%08x",
                 r100, r700, r704, r708, r70c, subc, mthd, cls & 0xffffu, obj0 & 0xffffu, obj1 & 0xffffu, pb0, pbm0, pbd0);
        strK("nv", "fail-trap", tr);
        PSLOG("nv-trap: %s", tr);
    }
    bool st = chanStop();
    strK("nv", "stopped", st ? "Yes" : "No");
    fSession = 2; fCodeValid = false;
    PSLOG("nv: %s (ctx %u chid %u) (%s)", why, faultCid, faultChid, t);
}

// 0.46.0 (v7.0): per-channel idle wait (does NOT wait on other hardware channels' GR activity)
bool PascalGPU::nvChanIdle(NvChan &ch, uint32_t tmoMs) {
    const uint64_t t0 = nowNs();
    uint32_t stable = 0;
    const bool singleHw = (fNvHwChActive <= 1u);
    for (uint32_t i = 0;; i++) {
        bool idle = (int32_t)(vR(ch.sem + kNvSemOff) - ch.seq) >= 0 && vR(ch.userd + 0x88u) == ch.put &&
                    (!singleHw || !(rd32(NV_PFIFO_ENGN_STAT + 0 * 8) & 0x80000000u));
        stable = idle ? stable + 1 : 0;
        if (stable >= 2) return true;
        if (nowNs() - t0 > (uint64_t)tmoMs * 1000000ull) return false;
        if (i < 4) IODelay(2); else if (i < 200) IODelay(15); else IOSleep(1);
    }
}

bool PascalGPU::nvIdle(uint32_t tmoMs) { return nvChanIdle(fNvCh[0], tmoMs); }

// 0.46.41: wait for cid's hardware channel to go idle while dropping fCmdLock between polls whenever the
// channel is actually busy, so a background app's nvUnbind/nvBoFree never stalls WindowServer on channel 0.
// Called with fCmdLock held; returns with fCmdLock held (and fV refreshed on true).
bool PascalGPU::nvChanWaitIdleUnlocked(uint32_t cid, uint32_t tmoMs) {
    const uint64_t t0 = nowNs();
    uint64_t step250us = 0;
    nanoseconds_to_absolutetime(250000ull, &step250us);
    for (uint32_t i = 0;; i++) {
        if (!fNvMap || !fNvBo || fNvGen != fOpenGen || fSession != 1 ||
            !cid || cid > kNvClients || !fNvCtx[cid].used || fNvCtx[cid].state != kNvCtxActive || !nvVram())
            return false;
        nvSync();
        NvChan &ch = fNvCh[fNvCtx[cid].ch];
        if (!ch.hwUp || cid != ch.cur) return true;
        const bool singleHw = (fNvHwChActive <= 1u);
        auto isIdle = [&]() -> bool {
            return (int32_t)(vR(ch.sem + kNvSemOff) - ch.seq) >= 0 && vR(ch.userd + 0x88u) == ch.put &&
                   (!singleHw || !(rd32(NV_PFIFO_ENGN_STAT + 0 * 8) & 0x80000000u));
        };
        if (isIdle()) {
            IODelay(2);
            if (isIdle()) return true;
        }
        if (nowNs() - t0 > (uint64_t)tmoMs * 1000000ull) return false;
        fV = nullptr;
        IOLockUnlock(fCmdLock);
        if (i < 16) IODelay(15);
        else if (i < 96) {
            assert_wait_deadline((event_t)&fNvSeq, THREAD_INTERRUPTIBLE, mach_absolute_time() + step250us);
            thread_block(THREAD_CONTINUE_NULL);
        } else IOSleep(1);
        IOLockLock(fCmdLock);
    }
}

bool PascalGPU::nvTlb(uint32_t pd3) {
    if (!pd3) pd3 = kGdPd3;
    OSSynchronizeIO();
    (void)vR(pd3);
    waitReg(NV_MMU_CTRL, 0x00ff0000, true, 2000);
    wr32(NV_MMU_INV_PDB, (pd3 >> 12) << 4);
    wr32(NV_MMU_INV_PDB_HI, 0);
    wr32(NV_MMU_INV_TRIGGER, 0x80000001);
    return waitReg(NV_MMU_CTRL, 0x00008000, true, 2000);
}

int PascalGPU::nvSlot(uint32_t cid, uint64_t handle) const {
    uint32_t s = (uint32_t)(handle & 0xfff);
    if (!cid || handle >> 32 || !s || s > kNvBoSlots) return -1;
    const NvBo &b = fNvBo[s - 1];
    return b.used && b.cid == cid && b.gen == (uint32_t)(handle >> 12) ? (int)(s - 1) : -1;
}

// 0.42.0: page-table pages come from a bitmap over the VRAM pool and go back to it when a client closes
uint32_t PascalGPU::nvTable() {
    for (uint32_t w = 0; w < kNvPoolTables / 32; w++) {
        if (fNvPoolUsed[w] == 0xffffffffu) continue;
        uint32_t bit = (uint32_t)__builtin_ctz(~fNvPoolUsed[w]);
        fNvPoolUsed[w] |= 1u << bit;
        uint32_t t = kNvPool + (w * 32 + bit) * 0x1000;
        for (uint32_t o = 0; o < 0x1000; o += 4) vW(t + o, 0);
        OSSynchronizeIO();
        return t;
    }
    return 0;
}

void PascalGPU::nvTableFree(uint32_t t) {
    if (t < kNvPool || t >= kNvPoolEnd || (t & 0xfff)) return;
    const uint32_t i = (t - kNvPool) >> 12;
    fNvPoolUsed[i / 32] &= ~(1u << (i % 32));
}

// return every table of an address space that the GPU can no longer walk (not current, or idle + TLB)
void PascalGPU::nvCtxFree(uint32_t cid) {
    NvCtx &c = fNvCtx[cid];
    for (uint32_t e = 0; e < kNvPd1Hi - kNvPd1Lo; e++) {
        const uint32_t pd0 = c.pd0[e];
        if (!pd0) continue;
        for (uint32_t k = 0; k < 256; k++) {
            const uint32_t pt = pdeTable(vR(pd0 + k * 16 + 8));
            if (pt) nvTableFree(pt);
        }
        nvTableFree(pd0);
        c.pd0[e] = 0;
    }
}

// write a context's PD1 entries (cid 0: none) into channel ch's live PD1
void PascalGPU::nvLivePd1(NvChan &ch, uint32_t cid) {
    for (uint32_t e = 0; e < kNvPd1Hi - kNvPd1Lo; e++) {
        const uint32_t pd0 = cid ? fNvCtx[cid].pd0[e] : 0;
        const uint32_t at = ch.pd1 + (kNvPd1Lo + e) * 8u;
        vW(at + 4u, 0); vW(at, pd0 ? gp100Pde(pd0) : 0);
    }
}

// Software context switch on a shared channel (never runs on 1:1 dedicated hardware channels)
bool PascalGPU::nvSwitch(NvChan &ch, uint32_t cid) {
    if (ch.cur == cid) return true;
    if (ch.cur != 0 && !nvChanIdle(ch, kNvSwitchMs)) {
        const uint64_t now = nowNs();
        if (!ch.stallNs || now - ch.stallLastNs > 1000000000ull) ch.stallNs = now;
        ch.stallLastNs = now;
        if (now - ch.stallNs > (uint64_t)kNvStallMs * 1000000ull) { nvFail("contesto bloccato: nessun cambio possibile"); ch.stallNs = 0; }
        return false;
    }
    ch.stallNs = 0;
    nvLivePd1(ch, cid);
    if (!nvTlb(ch.pd3)) { nvFail("TLB nel cambio di contesto"); return false; }
    if (ch.cur != 0) fNvSwitchCount++;
    ch.cur = cid;
    if (&ch == &fNvCh[0]) fNvCur = cid;
    return true;
}

// PT covering va in cid's address space (PD0 from cid's shadow PD1 -> PT); 0 if absent/exhausted
uint32_t PascalGPU::nvPt(uint32_t cid, uint64_t va, bool alloc) {
    const uint32_t e = (uint32_t)((va >> 29) & 0x1ff);
    if (!cid || cid > kNvClients || e < kNvPd1Lo || e >= kNvPd1Hi) return 0;
    NvChan &ch = fNvCh[fNvCtx[cid].ch];
    uint32_t &pd0 = fNvCtx[cid].pd0[e - kNvPd1Lo];
    if (!pd0) {
        if (!alloc || !(pd0 = nvTable())) return 0;
        if (ch.hwUp && cid == ch.cur) { const uint32_t at = ch.pd1 + e * 8u; vW(at + 4u, 0); vW(at, gp100Pde(pd0)); }
    }
    if (pd0 < kNvPool || pd0 >= kNvPoolEnd) return 0;      // never write through a kernel table
    const uint32_t pd0e = pd0 + (uint32_t)((va >> 21) & 0xff) * 16 + 8;
    uint32_t pt = pdeTable(vR(pd0e));
    if (!pt) {
        if (!alloc || !(pt = nvTable())) return 0;
        vW(pd0e + 4, 0); vW(pd0e, gp100Pde(pt));
    }
    return pt >= kNvPool && pt < kNvPoolEnd ? pt : 0;
}

void PascalGPU::nvClear(uint32_t cid, uint64_t va, uint64_t size) {
    uint64_t cachedSpan = UINT64_MAX;
    uint32_t cachedPt = 0;
    for (uint64_t o = 0; o < size; o += 0x1000) {
        const uint64_t cur = va + o;
        const uint64_t span = cur >> 21;
        if (span != cachedSpan) {
            cachedPt = nvPt(cid, cur, false);
            cachedSpan = span;
        }
        if (cachedPt) ptSet(cachedPt, (uint32_t)((cur >> 12) & 0x1ff), 0, 0);
    }
}

// teardown/stop only: the GPU cannot reach any BO any more
void PascalGPU::nvFreeBo(uint32_t i) { nvRelease(i, true); }

// Release a BO slot. Unless `safe`, pages the GPU may still translate (fNvMayUse) are parked, still wired,
// until a verified power-off; with the quarantine full they are leaked rather than released.
int PascalGPU::nvVramAlloc(uint32_t nchunks) {
    if (!nchunks || nchunks > fNvVramChunks) return -1;
    auto scan = [&](uint32_t lo, uint32_t hi) -> int {
        uint32_t run = 0, start = lo;
        for (uint32_t c = lo; c < hi; c++) {
            if (fNvVramUsed[c >> 5] & (1u << (c & 31))) {
                run = 0; start = c + 1;
            } else if (++run == nchunks) {
                for (uint32_t k = start; k < start + nchunks; k++) fNvVramUsed[k >> 5] |= (1u << (k & 31));
                fNvVramRover = (start + nchunks < fNvVramChunks) ? (start + nchunks) : 0;
                return (int)start;
            }
        }
        return -1;
    };
    int s = scan(fNvVramRover, fNvVramChunks);
    if (s < 0 && fNvVramRover > 0) s = scan(0, fNvVramRover + nchunks < fNvVramChunks ? fNvVramRover + nchunks : fNvVramChunks);
    return s;
}

void PascalGPU::nvVramFree(uint32_t start, uint32_t nchunks) {
    if (start >= fNvVramChunks || nchunks > fNvVramChunks - start) return;
    for (uint32_t k = start; k < start + nchunks; k++) fNvVramUsed[k >> 5] &= ~(1u << (k & 31));
}

void PascalGPU::nvRelease(uint32_t i, bool safe) {
    NvBo &b = fNvBo[i];
    if (!b.used) return;
    if (b.isVram) {
        if (safe || !fNvMayUse || !b.bound) {
            nvVramFree(b.vramStart, b.vramChunks);
        } else {
            bool parked = false;
            for (uint32_t q = 0; q < 64 && !parked; q++) {
                if (!fNvVramQuar[q].chunks) {
                    fNvVramQuar[q] = { b.vramStart, b.vramChunks };
                    parked = true;
                }
            }
            if (!parked) PSLOG("nv: VRAM quarantine full, %u chunks at %u leaked", b.vramChunks, b.vramStart);
            strK("nv", "quarantine", "Yes");
        }
        const uint64_t bytes = (uint64_t)b.vramChunks * kNvVramChunk;
        if (fNvVramTotal >= bytes) fNvVramTotal -= bytes;
        if (fNvVramBoCount > 0) fNvVramBoCount--;
        b = {};
        return;
    }
    bool parked = false;
    if (!safe && fNvMayUse && b.bound) {
        for (uint32_t q = 0; q < 64 && !parked; q++)
            if (!fNvQuar[q].md) { fNvQuar[q] = { b.md, b.dma }; parked = true; }
        if (!parked) PSLOG("nv: quarantine full, BO of %llu bytes leaked", (unsigned long long)b.size);
        strK("nv", "quarantine", "Yes");
    } else {
        if (b.dma) { b.dma->clearMemoryDescriptor(); OSSafeReleaseNULL(b.dma); }
        b.md->complete();
        OSSafeReleaseNULL(b.md);                           // a user mapping keeps its own reference
    }
    b.md = nullptr; b.dma = nullptr; b.used = false; b.isVram = false; b.isImported = false;
    fNvTotal -= b.size;
    b.size = 0; b.maps = 0; b.bound = false; b.cid = 0;
}

void PascalGPU::nvDrainQuar() {
    for (uint32_t q = 0; q < 64; q++) {
        NvQuar &x = fNvQuar[q];
        if (x.md) {
            if (x.dma) { x.dma->clearMemoryDescriptor(); OSSafeReleaseNULL(x.dma); }
            x.md->complete();
            OSSafeReleaseNULL(x.md);
        }
        NvVramQuar &v = fNvVramQuar[q];
        if (v.chunks) {
            nvVramFree(v.start, v.chunks);
            v.start = 0; v.chunks = 0;
        }
    }
}

uint32_t PascalGPU::nvOpenCtx(bool isWindowServer) {
    if (!fCmdLock) return 0;
    IOLockLock(fCmdLock);
    uint32_t cid = 0;
    for (uint32_t c = 1; c <= kNvClients && !cid; c++)
        if (!fNvCtx[c].used) {
            cid = c;
            fNvCtx[c].used = true;
            fNvCtx[c].state = kNvCtxActive;
            fNvCtx[c].faultCount = 0;
            fNvCtx[c].mapHead = -1;
            bzero(fNvCtx[c].pd0, sizeof fNvCtx[c].pd0);
            // 0.46.0 (v7.0): channel routing policy
            // pga_hwch=1: all share ch 0; pga_hwch=2: WS->ch 0, Apps->ch 1;
            // pga_hwch>2 (default 16): WS->ch 0, Apps->free 1:1 dedicated ch [1..N-2], overflow->ch N-1.
            uint8_t chosen = 0;
            const uint32_t maxCh = (gPgaHwCh >= 1u && gPgaHwCh <= kNvMaxHwCh) ? gPgaHwCh : kNvMaxHwCh;
            if (maxCh == 1u || isWindowServer) {
                chosen = 0;
            } else if (maxCh == 2u) {
                chosen = 1;
            } else {
                chosen = (uint8_t)(maxCh - 1u);             // shared overflow pool if all dedicated slots busy
                for (uint32_t i = 1u; i < maxCh - 1u; i++) {
                    if (fNvCh[i].refs == 0) { chosen = (uint8_t)i; break; }
                }
            }
            fNvCtx[c].ch = chosen;
            fNvCh[chosen].refs++;
        }
    IOLockUnlock(fCmdLock);
    return cid;
}

IOReturn PascalGPU::nvBoAlloc(uint32_t cid, uint64_t size, uint64_t flags, uint64_t out[2]) {
    if (!cid || cid > kNvClients || !size || (size & 0xfff) || size > kNvBoMax || (flags & ~1ull)) return kIOReturnBadArgument;
    if (!fCmdLock) return kIOReturnNotReady;
    const bool wantVram = (flags & 1ull) != 0;
    // 0.46.41: allocate, wire, DMA-bind, and zero sysmem BOs outside fCmdLock so large allocations
    // never stall WindowServer GPU submissions / fence waits on other channels.
    IOBufferMemoryDescriptor *preBmd = nullptr;
    IODMACommand *preDma = nullptr;
    if (!wantVram) {
        preBmd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, size, 0x000000FFFFFFF000ULL);
        if (preBmd && preBmd->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(preBmd);
        if (preBmd) {
            // 64 address bits: never bounce (the GPU must see the very pages the CPU maps); the
            // 40-bit limit of the PTE is checked page by page at bind time
            preDma = IODMACommand::withSpecification(kIODMACommandOutputHost64, 64, 0, IODMACommand::kMapped, 0, 4096);
            if (!preDma || preDma->setMemoryDescriptor(preBmd) != kIOReturnSuccess) {
                OSSafeReleaseNULL(preDma);
                preBmd->complete();
                OSSafeReleaseNULL(preBmd);
            }
        }
        if (!preBmd) return kIOReturnNoMemory;
        bzero(preBmd->getBytesNoCopy(), (size_t)size);
        OSSynchronizeIO();
    }
    IOLockLock(fCmdLock);
    IOReturn r = kIOReturnSuccess;
    int slot = -1;
    if (!nvTables()) r = kIOReturnNoMemory;
    else if (!wantVram && fNvTotal + size > kNvTotalMax) r = kIOReturnNoResources;
    else {
        for (uint32_t i = 0; i < kNvBoSlots && slot < 0; i++) if (!fNvBo[i].used) slot = (int)i;
        if (slot < 0) r = kIOReturnNoResources;
    }
    if (r == kIOReturnSuccess && wantVram) {
        const uint32_t nchunks = (uint32_t)((size + kNvVramChunk - 1) / kNvVramChunk);
        const int start = nvVramAlloc(nchunks);
        if (start < 0) r = kIOReturnNoResources;
        else {
            NvBo &b = fNvBo[slot];
            b = {};
            b.used = true; b.isVram = true;
            b.vramStart = (uint32_t)start; b.vramChunks = nchunks;
            b.vramPhys = nvVramChunkPhys((uint32_t)start);
            b.size = size; b.maps = 0; b.bound = false; b.cid = cid;
            b.gen = (++fNvBoGen) & 0xfffff;
            if (!b.gen) b.gen = (++fNvBoGen) & 0xfffff;
            fNvVramTotal += (uint64_t)nchunks * kNvVramChunk;
            fNvVramBoCount++;
            out[0] = ((uint64_t)b.gen << 12) | (uint64_t)(slot + 1);
            out[1] = size;
            const uint32_t _mb = (uint32_t)(fNvVramTotal >> 20);
            if (fNvVramBoCount <= 4 || (++fNvStatTick & 63u) == 0 ||
                (_mb > fNvLastStatMb ? _mb - fNvLastStatMb : fNvLastStatMb - _mb) >= 16u) {
                fNvLastStatMb = _mb;
                putK("nv", "vram-used-mb", _mb);
                putK("nv", "vram-bos", fNvVramBoCount);
            }
        }
    } else if (r == kIOReturnSuccess) {
        NvBo &b = fNvBo[slot];
        b = {};
        b.md = preBmd; preBmd = nullptr;
        b.dma = preDma; preDma = nullptr;
        b.used = true; b.isVram = false; b.isImported = false;
        b.size = size; b.maps = 0; b.bound = false; b.cid = cid;
        b.gen = (++fNvBoGen) & 0xfffff;
        if (!b.gen) b.gen = (++fNvBoGen) & 0xfffff;
        fNvTotal += size;
        out[0] = ((uint64_t)b.gen << 12) | (uint64_t)(slot + 1);
        out[1] = size;
    }
    IOLockUnlock(fCmdLock);
    if (preDma) { preDma->clearMemoryDescriptor(); OSSafeReleaseNULL(preDma); }
    if (preBmd) { preBmd->complete(); OSSafeReleaseNULL(preBmd); }
    return r;
}

// 0.45.0 (v6.23): import page-aligned user-space memory (e.g. IOSurface or MTLBuffer NoCopy)
// directly as a GPU-accessible sysmem BO for VK_EXT_external_memory_host zero-copy DMA.
static int gPgaHostImportOn = 1;   // boot-arg pga_hostimport=0 disables host-page import

IOReturn PascalGPU::nvBoImportHost(uint32_t cid, task_t task, uint64_t addr, uint64_t size, uint64_t flags, uint64_t out[2]) {
    if (!gPgaHostImportOn) return kIOReturnUnsupported;
    if (!cid || cid > kNvClients || !task || !addr || !size || ((addr | size) & 0xfff) ||
        size > kNvBoMax || flags != 0 || addr > UINT64_MAX - size) return kIOReturnBadArgument;
    if (!fCmdLock) return kIOReturnNotReady;

    // Wire and validate user pages outside fCmdLock so page faulting never stalls GPU submission.
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
        (mach_vm_address_t)addr, (mach_vm_size_t)size, kIODirectionInOut, task);
    if (!md) return kIOReturnVMError;
    if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        md->release();
        return kIOReturnVMError;
    }
    IODMACommand *dma = IODMACommand::withSpecification(
        kIODMACommandOutputHost64, 64, 0, IODMACommand::kMapped, 0, 4096);
    if (!dma || dma->setMemoryDescriptor(md) != kIOReturnSuccess) {
        OSSafeReleaseNULL(dma);
        md->complete();
        md->release();
        return kIOReturnNoMemory;
    }
    // Pre-verify every DMA segment is page-aligned and fits within Pascal's 40-bit PTE address range.
    bool dmaOk = true;
    UInt64 at = 0;
    while (dmaOk && at < size) {
        IODMACommand::Segment64 seg[16];
        UInt32 n = 16;
        if (dma->genIOVMSegments(&at, seg, &n) != kIOReturnSuccess || !n) { dmaOk = false; break; }
        for (UInt32 i = 0; i < n; i++) {
            if ((seg[i].fIOVMAddr & 0xfff) || (seg[i].fLength & 0xfff) ||
                seg[i].fIOVMAddr + seg[i].fLength > (1ULL << 40)) {
                dmaOk = false;
                break;
            }
        }
    }
    if (!dmaOk) {
        dma->clearMemoryDescriptor();
        dma->release();
        md->complete();
        md->release();
        return kIOReturnVMError;
    }

    IOLockLock(fCmdLock);
    IOReturn r = kIOReturnSuccess;
    int slot = -1;
    if (!nvTables()) r = kIOReturnNoMemory;
    else if (fNvTotal + size > kNvTotalMax) r = kIOReturnNoResources;
    else {
        for (uint32_t i = 0; i < kNvBoSlots && slot < 0; i++) if (!fNvBo[i].used) slot = (int)i;
        if (slot < 0) r = kIOReturnNoResources;
    }
    if (r == kIOReturnSuccess) {
        NvBo &b = fNvBo[slot];
        b = {};
        b.md = md;
        b.dma = dma;
        b.used = true;
        b.isVram = false;
        b.isImported = true;
        b.size = size;
        b.maps = 0;
        b.bound = false;
        b.cid = cid;
        b.gen = (++fNvBoGen) & 0xfffff;
        if (!b.gen) b.gen = (++fNvBoGen) & 0xfffff;
        fNvTotal += size;
        out[0] = ((uint64_t)b.gen << 12) | (uint64_t)(slot + 1);
        out[1] = size;
    }
    IOLockUnlock(fCmdLock);
    if (r != kIOReturnSuccess) {
        dma->clearMemoryDescriptor();
        dma->release();
        md->complete();
        md->release();
    }
    return r;
}

IOMemoryDescriptor *PascalGPU::nvBoMemory(uint32_t cid, uint32_t handle) {
    if (!fCmdLock) return nullptr;
    IOLockLock(fCmdLock);
    IOMemoryDescriptor *md = nullptr;
    int s = fNvBo ? nvSlot(cid, handle) : -1;
    if (s >= 0 && fNvBo[s].md && !fNvBo[s].isImported) { md = fNvBo[s].md; md->retain(); }
    IOLockUnlock(fCmdLock);
    return md;
}

// 0.41.0: storage kinds a sysmem BO may carry (gp100 dev_mmu.h, the uncompressed kinds nil chooses on
// Pascal): pitch, Z16, S8Z24, S8, Z24S8, ZF32, ZF32_X24S8, generic 16Bx2. Compressed kinds need comptags.
static bool nvKindOk(uint64_t k) {
    return k == 0x00 || k == 0x01 || k == 0x11 || k == 0x2a || k == 0x46 || k == 0x7b || k == 0xc3 || k == 0xfe;
}

IOReturn PascalGPU::nvBind(uint32_t cid, uint64_t handle, uint64_t off, uint64_t va, uint64_t size, uint64_t kind) {
    if (((off | va | size) & 0xfff) || !size || va < kNvVaLo || va >= kNvVaHi || size > kNvVaHi - va || !nvKindOk(kind)) return kIOReturnBadArgument;
    if (!fCmdLock) return kIOReturnNotReady;
    IOLockLock(fCmdLock);
    IOReturn r = kIOReturnSuccess;
    int s = -1, m = -1;
    if (!fNvBo) r = kIOReturnBadArgument;
    else if (!nvVram()) r = fSession == 2 ? kIOReturnNotReady : kIOReturnNotOpen;
    if (r == kIOReturnSuccess) {
        nvSync();
        if (!nvChanEnsureHw(fNvCtx[cid].ch)) r = kIOReturnNotReady;
        else {
            NvChan &ch = fNvCh[fNvCtx[cid].ch];
            if (ch.cur == 0) ch.cur = cid;                  // 1:1 channel owns PD1 immediately -> 0 software switches
            s = nvSlot(cid, handle);
            if (s < 0) r = kIOReturnBadArgument;
        }
    }
    if (r == kIOReturnSuccess) {
        NvBo &b = fNvBo[s];
        if (off > b.size || size > b.size - off) r = kIOReturnBadArgument;
        for (int32_t k = fNvCtx[cid].mapHead; r == kIOReturnSuccess && k >= 0; k = fNvMap[k].nextCid) {
            const NvMap &x = fNvMap[k];
            if (va < x.va + x.size && x.va < va + size) r = kIOReturnExclusiveAccess;   // overlap
        }
        for (uint32_t i = 0; r == kIOReturnSuccess && i < fNvMapHi && m < 0; i++) if (!fNvMap[i].used) m = (int)i;
        if (r == kIOReturnSuccess && m < 0 && fNvMapHi < kNvMapSlots) m = (int)fNvMapHi;
        if (r == kIOReturnSuccess && m < 0) r = kIOReturnNoResources;
    }
    uint64_t done = 0;
    if (r == kIOReturnSuccess) {
        NvBo &b = fNvBo[s];
        uint64_t cachedSpan = UINT64_MAX;
        uint32_t cachedPt = 0;
        if (b.isVram) {
            for (; done < size; done += 0x1000) {
                const uint64_t cur = va + done;
                const uint64_t span = cur >> 21;
                if (span != cachedSpan) {
                    cachedPt = nvPt(cid, cur, true);
                    cachedSpan = span;
                }
                if (!cachedPt) { r = kIOReturnNoResources; break; }
                ptSet(cachedPt, (uint32_t)((cur >> 12) & 0x1ff), b.vramPhys + off + done, kPteVram | (kind << 56));
            }
        } else while (r == kIOReturnSuccess && done < size) {
            IODMACommand::Segment64 seg[16]; UInt32 n = 16; UInt64 at = off + done;
            if (b.dma->genIOVMSegments(&at, seg, &n) != kIOReturnSuccess || !n) { r = kIOReturnVMError; break; }
            for (UInt32 i = 0; r == kIOReturnSuccess && i < n && done < size; i++) {
                if ((seg[i].fIOVMAddr & 0xfff) || (seg[i].fLength & 0xfff) || seg[i].fIOVMAddr + seg[i].fLength > (1ULL << 40)) { r = kIOReturnVMError; break; }
                for (UInt64 p = 0; p < seg[i].fLength && done < size; p += 0x1000, done += 0x1000) {
                    const uint64_t cur = va + done;
                    const uint64_t span = cur >> 21;
                    if (span != cachedSpan) {
                        cachedPt = nvPt(cid, cur, true);
                        cachedSpan = span;
                    }
                    if (!cachedPt) { r = kIOReturnNoResources; break; }
                    ptSet(cachedPt, (uint32_t)((cur >> 12) & 0x1ff), seg[i].fIOVMAddr + p, kPteSys | (kind << 56));
                }
            }
        }
        if (r != kIOReturnSuccess) nvClear(cid, va, done);
        // a context that is not current is not walked by the GPU; its TLB entries were flushed when it
        // was switched out and the next switch flushes again
        NvChan &ch = fNvCh[fNvCtx[cid].ch];
        if (cid == ch.cur && !nvTlb(ch.pd3)) {
            // translations of this range may be cached: keep the BO counted as reachable (0.41.0)
            nvClear(cid, va, done);
            b.bound = true; fNvMayUse = true;
            nvFail("TLB dopo vm-bind"); r = kIOReturnNotReady;
        }
        else if (r == kIOReturnSuccess) {
            fNvMap[m] = { va, size, off, (uint32_t)s, cid, -1, -1, true };
            nvMapLink(cid, m);
            if ((uint32_t)m + 1 > fNvMapHi) fNvMapHi = (uint32_t)m + 1;
            b.maps++;
            b.bound = true;
            fNvMayUse = true;
        }
    }
    fV = nullptr;
    IOLockUnlock(fCmdLock);
    return r;
}

IOReturn PascalGPU::nvUnbind(uint32_t cid, uint64_t va, uint64_t size) {
    if (!cid || cid > kNvClients || ((va | size) & 0xfff) || !size) return kIOReturnBadArgument;
    if (!fCmdLock) return kIOReturnNotReady;
    IOLockLock(fCmdLock);
    IOReturn r = kIOReturnSuccess;
    int m = -1;
    if (!fNvMap || !nvVram()) r = fSession == 2 ? kIOReturnNotReady : kIOReturnNotOpen;
    else {
        nvSync();
        for (int32_t k = fNvCtx[cid].mapHead; k >= 0 && m < 0; k = fNvMap[k].nextCid)
            if (fNvMap[k].va == va && fNvMap[k].size == size) m = (int)k;
        if (m < 0) r = kIOReturnBadArgument;
        else if (!nvChanWaitIdleUnlocked(cid, 2000)) {
            r = (fSession == 1 && fNvGen == fOpenGen) ? kIOReturnBusy : (fSession == 2 ? kIOReturnNotReady : kIOReturnNotOpen);
        } else {
            // Re-locate mapping under fCmdLock in case another thread of cid modified it while unlocked.
            m = -1;
            for (int32_t k = fNvCtx[cid].mapHead; k >= 0 && m < 0; k = fNvMap[k].nextCid)
                if (fNvMap[k].va == va && fNvMap[k].size == size) m = (int)k;
            if (m < 0) r = kIOReturnBadArgument;
        }
    }
    if (r == kIOReturnSuccess) {
        nvClear(cid, va, size);
        NvBo &ub = fNvBo[fNvMap[m].bo];
        ub.maps--;
        nvMapUnlink(m);
        NvChan &ch = fNvCh[fNvCtx[cid].ch];
        if (ch.hwUp && cid == ch.cur && !nvTlb(ch.pd3)) { nvFail("TLB dopo vm-unbind"); r = kIOReturnNotReady; }
        else if (!ub.maps) ub.bound = false;               // GPU idle (or not in this context) and no translation left
    }
    fV = nullptr;
    IOLockUnlock(fCmdLock);
    return r;
}

IOReturn PascalGPU::nvBoFree(uint32_t cid, uint64_t handle) {
    if (!fCmdLock) return kIOReturnNotReady;
    IOLockLock(fCmdLock);
    IOReturn r = kIOReturnSuccess;
    int s = fNvBo ? nvSlot(cid, handle) : -1;
    if (s < 0) r = kIOReturnBadArgument;
    else if (fNvBo[s].maps && fNvGen == fOpenGen && fSession == 1 && nvVram()) {
        // still bound in the live session: drain only this channel (dropping fCmdLock if busy), then re-validate & unbind
        if (!nvChanWaitIdleUnlocked(cid, 2000)) {
            if (fNvGen == fOpenGen && fSession == 1) r = kIOReturnBusy;
            fV = nullptr;
        } else {
            s = fNvBo ? nvSlot(cid, handle) : -1;
            if (s < 0) r = kIOReturnBadArgument;
            else if (fNvBo[s].maps) {
                NvChan &ch = fNvCh[fNvCtx[cid].ch];
                for (int32_t k = fNvCtx[cid].mapHead; k >= 0; ) {
                    int32_t nxt = fNvMap[k].nextCid;
                    if (fNvMap[k].bo == (uint32_t)s) { nvClear(cid, fNvMap[k].va, fNvMap[k].size); nvMapUnlink(k); }
                    k = nxt;
                }
                fNvBo[s].maps = 0;
                if (ch.hwUp && cid == ch.cur && !nvTlb(ch.pd3)) nvFail("TLB dopo bo-free");
                else { fNvBo[s].bound = false; nvRelease((uint32_t)s, true); }   // translations gone, channel idle
            }
            fV = nullptr;
        }
    }
    if (r == kIOReturnSuccess && s >= 0 && fNvBo && fNvBo[s].used) {
        // never mapped, or mapped in a stale/stopped session: release only if no channel may still run
        // those PTEs (fNvMayUse), else quarantine
        for (int32_t k = fNvCtx[cid].mapHead; k >= 0; ) {
            int32_t nxt = fNvMap[k].nextCid;
            if (fNvMap[k].bo == (uint32_t)s) nvMapUnlink(k);
            k = nxt;
        }
        nvRelease((uint32_t)s, false);                     // parks it only if bound && fNvMayUse
    }
    IOLockUnlock(fCmdLock);
    return r;
}

// flags: bit 0 SYNC (GP_ENTRY1 bit 31); bit 1 (0.42.0, segment 0 only) = state-restore preamble: run only
// if another context's state may be loaded in GR (fNvStateCtx != cid), else skipped; bit 2 (segment 0
// only) = more batches of the same command buffer follow (other contexts wait); bit 3 (segment 0 only) =
// this is such a later batch: refused with Aborted if the hold lapsed meanwhile
IOReturn PascalGPU::nvSubmit(uint32_t cid, const void *segs, uint32_t bytes, uint64_t out[1]) {
    if (!cid || cid > kNvClients || !segs || !bytes || bytes % sizeof(NvSeg) || bytes / sizeof(NvSeg) > kNvSegMax) return kIOReturnBadArgument;
    uint32_t n = bytes / sizeof(NvSeg);
    NvSeg sg[kNvSegMax];
    memcpy(sg, segs, bytes);                               // read the user's array exactly once
    for (uint32_t i = 0; i < n; i++)
        if ((sg[i].flags & ~(i == 0 ? 15u : 1u)) || !sg[i].ndw || sg[i].ndw > 0x1fffff || (sg[i].va & 3) ||
            sg[i].va < kNvVaLo || sg[i].va >= kNvVaHi || (uint64_t)sg[i].ndw * 4 > kNvVaHi - sg[i].va) return kIOReturnBadArgument;
    const bool restore = sg[0].flags & 2u;
    if (restore && n < 2) return kIOReturnBadArgument;    // a preamble alone has nothing to restore for
    if (!fCmdLock) return kIOReturnNotReady;
    IOLockLock(fCmdLock);
    IOReturn r = kIOReturnSuccess;
    if (fNvCtx[cid].state != kNvCtxActive) r = kIOReturnNotReady;
    else if (!fNvMap || !nvVram()) r = fSession == 2 ? kIOReturnNotReady : kIOReturnNotOpen;
    else {
        nvSync();
        for (uint32_t i = 0; r == kIOReturnSuccess && i < n; i++) {   // each segment inside one of cid's live bindings
            const uint64_t a = sg[i].va, e = a + (uint64_t)sg[i].ndw * 4;
            bool in = false;
            for (int32_t k = fNvCtx[cid].mapHead; k >= 0 && !in; k = fNvMap[k].nextCid)
                in = a >= fNvMap[k].va && e <= fNvMap[k].va + fNvMap[k].size;
            if (!in) r = kIOReturnBadArgument;
        }
    }
    char t[400]; t[0] = 0;
    if (r == kIOReturnSuccess && jobErrors(t, sizeof t)) { strK("nv", "errors", t); r = kIOReturnNotReady; }
    if (r == kIOReturnSuccess && !nvChanEnsureHw(fNvCtx[cid].ch)) r = kIOReturnNotReady;
    NvChan &ch = fNvCh[fNvCtx[cid].ch];
    // 0.46.0 (v7.0): hold, stateCtx, cur, put, seq are all per hardware channel!
    // One app holding a split command buffer never blocks WindowServer or any other hardware channel.
    if (r == kIOReturnSuccess && ch.hold && (ch.hold != cid || !(sg[0].flags & 8u))) {
        const uint64_t now = nowNs();
        const bool retired = (int32_t)(vR(ch.sem + kNvSemOff) - ch.seq) >= 0;
        if (!retired) ch.holdIdleNs = 0;
        else if (!ch.holdIdleNs) ch.holdIdleNs = now;
        if (now - ch.holdStartNs > (uint64_t)kNvStallMs * 1000000ull ||
            (ch.holdIdleNs && now - ch.holdIdleNs > (uint64_t)kNvHoldMs * 1000000ull)) ch.hold = 0;
        else r = kIOReturnBusy;
    }
    if (r == kIOReturnSuccess && (sg[0].flags & 8u) && ch.hold != cid) r = kIOReturnAborted;
    if (r == kIOReturnSuccess && !nvSwitch(ch, cid)) r = fSession == 1 ? kIOReturnBusy : kIOReturnNotReady;
    const bool skip = restore && ch.stateCtx == cid;
    const uint32_t first = skip ? 1 : 0, cnt = n - first;
    if (r == kIOReturnSuccess) {
        // room: cnt + 1 GPFIFO entries (GP_GET from this channel's USERD) and <= kNvInflight - 1 pending.
        // Wait at most 2 ms under fCmdLock before returning kIOReturnBusy so other channels are never starved.
        const uint32_t seq = ch.seq + 1 ? ch.seq + 1 : 1;
        const uint64_t t0 = nowNs();
        for (uint32_t i = 0;; i++) {
            uint32_t get = vR(ch.userd + 0x88u) & kGcGpfifoMask, room = (get - ch.put - 1u) & kGcGpfifoMask;
            if (room >= cnt + 1 && (int32_t)(vR(ch.sem + kNvSemOff) - (seq - kNvInflight)) >= 0) break;
            if (rd32(NV_PFIFO_MMU_FAULT_ID) || rd32(0x400100) || rd32(0x400108)) { nvFail("errore GPU in attesa di spazio"); r = kIOReturnNotReady; break; }
            if (nowNs() - t0 > 2000000ull) { r = kIOReturnBusy; if (ch.hold == cid) ch.holdIdleNs = 0; break; }
            IODelay(20);
        }
    }
    if (r == kIOReturnSuccess) {
        if (!++ch.seq) ch.seq = 1;                          // 0 is never a valid fence (nvWait rejects it)
        const uint32_t seq = ch.seq, slot = kNvTrailer + (seq & 31) * 0x20;
        fNvUsedGen = fOpenGen;                              // GR state now belongs to native clients
        ch.stateCtx = (restore || ch.stateCtx == cid) ? cid : 0;
        if (sg[0].flags & 4u) {
            if (ch.hold != cid || !(sg[0].flags & 8u)) ch.holdStartNs = nowNs();
            ch.hold = cid;
        } else ch.hold = 0;
        ch.holdIdleNs = 0;
        fNvCtx[cid].gen = fOpenGen;
        const uint32_t w[] = { pbHdr(0, 0x010, 4), 0, kGcSemVa + kNvSemOff, seq, 0x2u /* RELEASE, WFI, 16 byte */ };
        for (uint32_t i = 0; i < 5; i++) vW(ch.pb + slot + i * 4, w[i]);
        for (uint32_t i = first; i < n; i++) {
            vW(ch.gpfifo + ch.put * 8, (uint32_t)sg[i].va);
            vW(ch.gpfifo + ch.put * 8 + 4, (uint32_t)((sg[i].va >> 32) & 0xff) | (sg[i].ndw << 10) | ((sg[i].flags & 1u) << 31));
            ch.put = (ch.put + 1u) & kGcGpfifoMask;
        }
        vW(ch.gpfifo + ch.put * 8, kGcPbVa + slot);
        vW(ch.gpfifo + ch.put * 8 + 4, 5u << 10);
        ch.put = (ch.put + 1u) & kGcGpfifoMask;
        if (&ch == &fNvCh[0]) { fJobPut = ch.put; fNvSeq = ch.seq; }
        OSSynchronizeIO();
        (void)vR(ch.gpfifo);
        vW(ch.userd + 0x8cu, ch.put);
        OSSynchronizeIO();
        (void)vR(ch.userd + 0x8cu);
        out[0] = seq;
        if (((++fNvTempTick) & 0xffu) == 1u) {
            const int tc = gpuTemp();
            if (tc >= 0 && tc != fNvLastTempC) { fNvLastTempC = tc; put32("PS-temp-c", (uint32_t)tc); }
            putK("nv", "switches", fNvSwitchCount);
        }
    }
    fV = nullptr;
    IOLockUnlock(fCmdLock);
    return r;
}

// out[0]: 0 done, 1 timeout (session stays open), 2 GPU fault (session blocked, reset needed).
// 0.42.0: the lock is dropped between polls so other clients can submit/bind while one waits.
IOReturn PascalGPU::nvWait(uint32_t cid, uint64_t seq, uint64_t tmoMs, uint64_t out[1]) {
    if (!cid || cid > kNvClients || !seq || seq > 0xffffffffull || tmoMs > 10000) return kIOReturnBadArgument;
    if (!fCmdLock) return kIOReturnNotReady;
    const uint64_t t0 = nowNs();
    IOReturn r = kIOReturnSuccess;
    out[0] = 1;
    uint32_t gen0 = 0;
    uint64_t step250us = 0;
    nanoseconds_to_absolutetime(250000ull, &step250us);
    for (uint32_t i = 0;; i++) {
        IOLockLock(fCmdLock);
        bool stop = false;
        if (fNvCtx[cid].state != kNvCtxActive) { out[0] = 2; stop = true; }
        else if (!fNvMap || !nvVram()) { r = fSession == 2 ? kIOReturnNotReady : kIOReturnNotOpen; stop = true; }
        else {
            nvSync();
            NvChan &ch = fNvCh[fNvCtx[cid].ch];
            if (i == 0) gen0 = fNvCtx[cid].gen;            // generation of cid's last submit
            if (fOpenGen != gen0) { out[0] = 2; stop = true; }   // 0.42.0 review: session reopened, work was aborted
            else if (i == 0 && (int32_t)((uint32_t)seq - ch.seq) > 0) { r = kIOReturnBadArgument; stop = true; }   // never submitted
            else if ((int32_t)(vR(ch.sem + kNvSemOff) - (uint32_t)seq) >= 0) { out[0] = 0; fJobDone++; stop = true; }
            else if ((i == 0 || (i & 7) == 0 || i >= 20) && (rd32(NV_PFIFO_MMU_FAULT_ID) || rd32(0x400100) || rd32(0x400108))) { nvFail("errore GPU nel push"); out[0] = 2; stop = true; }
            else if (nowNs() - t0 >= tmoMs * 1000000ull) stop = true;
        }
        fV = nullptr;
        IOLockUnlock(fCmdLock);
        if (stop) break;
        if (i < 20) IODelay(15);
        else if (i < 120) {
            // 0.46.41: extend 250 us high-precision tier to ~25 ms so 60 Hz / Liquid Glass frames never hit coarse IOSleep(1).
            assert_wait_deadline((event_t)&fNvSeq, THREAD_INTERRUPTIBLE, mach_absolute_time() + step250us);
            thread_block(THREAD_CONTINUE_NULL);
        } else IOSleep(1);
    }
    return r;
}

// the client is gone: retire its work on its hardware channel, remove its address space, release BOs
void PascalGPU::nvClientClosed(uint32_t cid) {
    if (!cid || cid > kNvClients || !fCmdLock) return;
    IOLockLock(fCmdLock);
    fNvCtx[cid].state = kNvCtxClosing;
    NvChan &ch = fNvCh[fNvCtx[cid].ch];
    bool safe = true;                                       // its translations provably unreachable
    if (fNvBo && fNvMap) {
        safe = false;
        if (fNvGen == fOpenGen && fSession == 1 && nvVram()) {
            nvSync();
            if (ch.hwUp && ch.cur == cid) {
                const bool idle = nvChanIdle(ch, 2000);
                if (!idle) nvFail("GPU occupata: canale fermato prima di togliere le mappe");
                nvLivePd1(ch, 0);
                const bool tlb = nvTlb(ch.pd3);
                if (!tlb && fSession == 1) nvFail("TLB nella rimozione delle mappe");
                ch.cur = 0;
                safe = idle && tlb;
            } else safe = true;                             // switched out or channel never brought up
            if (safe) nvCtxFree(cid);                       // else its tables stay allocated until the next session
        }
        while (fNvCtx[cid].mapHead >= 0) nvMapUnlink(fNvCtx[cid].mapHead);
        for (uint32_t i = 0; i < kNvBoSlots; i++) {
            NvBo &b = fNvBo[i];
            if (!b.used || b.cid != cid) continue;
            b.maps = 0;
            if (safe) b.bound = false;
            nvRelease(i, safe);                             // parks bound BOs while fNvMayUse unless safe
        }
        fV = nullptr;
    }
    if (ch.stateCtx == cid) ch.stateCtx = 0;               // a later client on this channel must restore
    if (ch.hold == cid) ch.hold = 0;
    if (ch.cur == cid) ch.cur = 0;
    if (&ch == &fNvCh[0] && fNvCur == cid) fNvCur = 0;
    if (ch.refs > 0) ch.refs--;
    if (safe) {
        bzero(fNvCtx[cid].pd0, sizeof fNvCtx[cid].pd0);
        fNvCtx[cid].state = kNvCtxFree;
        fNvCtx[cid].used = false;
        fNvCtx[cid].ch = 0;
    } else {
        // 0.44.0: quarantine slot & page tables if GPU could still walk them
        fNvCtx[cid].state = kNvCtxFaulted;
    }
    IOLockUnlock(fCmdLock);
}

class PascalGPUUserClient : public IOUserClient {
    OSDeclareDefaultStructors(PascalGPUUserClient)
protected:
    PascalGPU *fOwner = nullptr;
    volatile UInt32 fClaimed = 0;                           // 0.42.0 review: CAS, so teardown runs once
private:
    bool fAdmin = false;
    bool fIsWindowServer = false;
    task_t fTask = nullptr;
    volatile UInt32 fCid = 0;                               // 0.42.0: native context, taken on first use
    // 0.42.0 review: calls in flight (externalMethod, clientMemoryForType) and the closing flag. Teardown
    // sets fClosing, waits for fBusy to drain, then frees the cid, so no call can use a cid after it was
    // freed (and reassigned to another process), and no cid can be taken after teardown.
    volatile SInt32 fBusy = 0;
    volatile UInt32 fClosing = 0;
    uint32_t cid();
    bool enter();
    void leave() { OSDecrementAtomic(&fBusy); }
    void teardown();
    IOReturn call(uint32_t selector, IOExternalMethodArguments *a);
    IOReturn memFor(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory);
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void stop(IOService *provider) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
};

OSDefineMetaClassAndStructors(PascalGPUUserClient, IOUserClient)

// V6.5: IOAccel-prefixed UserClient subclass vended through PG106Accel (IOAccelerator).
// Satisfies both Apple system.sb (iokit-connection "IOAccelerator") for App Store / macOS
// sandboxes and Chromium/Electron/WebKit (iokit-user-client-class-prefix "IOAccel").
class IOAccelPascalBridge : public PascalGPUUserClient {
    OSDeclareDefaultStructors(IOAccelPascalBridge)
    bool fRetainedOwner = false;
public:
    void setBridgeOwner(PascalGPU *o) {
        if (o) { o->retain(); fOwner = o; fRetainedOwner = true; }
    }
    bool start(IOService *provider) override {
        if (!fOwner || !fOwner->claimClient()) return false;
        fClaimed = 1;
        if (!IOUserClient::start(provider)) { fOwner->releaseClient(); fClaimed = 0; return false; }
        return true;
    }
    void free() override {
        if (fRetainedOwner && fOwner) {
            PascalGPU *o = fOwner;
            fOwner = nullptr;
            fRetainedOwner = false;
            o->release();
        }
        PascalGPUUserClient::free();
    }
};
OSDefineMetaClassAndStructors(IOAccelPascalBridge, PascalGPUUserClient)

bool PascalGPUUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) {
    // The legacy firmware/reset selectors remain administrator-only.  A local
    // user may open the same service only for the bounded compute session
    // selectors (6..9); those selectors accept signed v4 jobs, enforce fixed
    // VM ranges, and never expose MMIO or reset operations.
    fAdmin = clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
    bool allowed = fAdmin || clientHasPrivilege(securityID, kIOClientPrivilegeLocalUser) == kIOReturnSuccess;
    fIsWindowServer = false;
    if (owningTask) {
        // WindowServer runs as _windowserver (uid 88), not a console user, and opens this client
        // through NVK to enumerate the GPU for the display pipe.  Allow it by process name and
        // mark fIsWindowServer so it receives dedicated hardware GR ChID 0 in v7.0+.
        char nm[32] = {};
        proc_name(task_pid(owningTask), nm, (int)sizeof nm);
        if (strcmp(nm, "WindowServer") == 0) { allowed = true; fIsWindowServer = true; }
    }
    if (!allowed) return false;
    fTask = owningTask;
    return IOUserClient::initWithTask(owningTask, securityID, type, properties);
}

bool PascalGPUUserClient::start(IOService *provider) {
    fOwner = OSDynamicCast(PascalGPU, provider);
    if (!fOwner || !fOwner->claimClient()) return false;   // 0.42.0: up to kNvMaxUserClients at once
    fClaimed = 1;
    if (!IOUserClient::start(provider)) { fOwner->releaseClient(); fClaimed = 0; return false; }
    return true;
}

bool PascalGPUUserClient::enter() {
    OSIncrementAtomic(&fBusy);                              // full barrier, then check: pairs with teardown
    if (fClosing || !fClaimed) { leave(); return false; }
    return true;
}

void PascalGPUUserClient::teardown() {
    OSCompareAndSwap(0, 1, &fClosing);
    OSSynchronizeIO();
    while (fBusy > 0) IOSleep(1);                           // a push-wait in flight returns within 10 s
    if (!fOwner || !OSCompareAndSwap(1, 0, &fClaimed)) return;
    UInt32 c;
    do { c = fCid; } while (!OSCompareAndSwap(c, 0xffffffffu, &fCid));
    if (c && c != 0xffffffffu) fOwner->nvClientClosed(c);
    fOwner->releaseClient();
}

// 0.42.0: a native context for this connection (allocated once, even with concurrent first calls)
// (called only between enter() and leave(), so teardown cannot run concurrently)
uint32_t PascalGPUUserClient::cid() {
    const UInt32 cur = fCid;
    if (cur == 0xffffffffu) return 0;
    if (cur) return cur;
    uint32_t c = fOwner->nvOpenCtx(fIsWindowServer);
    if (!c) return 0;
    if (!OSCompareAndSwap(0, c, &fCid)) fOwner->nvClientClosed(c);   // another thread won: give it back
    return fCid == 0xffffffffu ? 0 : fCid;
}

IOReturn PascalGPUUserClient::clientClose() {
    teardown();
    terminate();
    return kIOReturnSuccess;
}

void PascalGPUUserClient::stop(IOService *provider) {
    teardown();
    IOUserClient::stop(provider);
}

IOReturn PascalGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                              IOExternalMethodDispatch *, OSObject *, void *) {
    if (!fOwner || !a || !enter()) return kIOReturnNotAttached;   // 0.41.0: never after clientClose
    IOReturn r = call(selector, a);
    leave();
    return r;
}

// Known-good kernel-waits default (same as the version the user confirmed ran smoothly): ON.
// boot-arg pga_surfwait=0 turns the kernel-waits path off (probe fails, WindowServer falls back to sync waits).
static int gPgaSurfOn = 1;   // boot-arg pga_surfwait=0/1 overrides (probe fails, WindowServer falls back when 0)
static void pgaSurfMark(uint32_t id, bool pending);

IOReturn PascalGPUUserClient::call(uint32_t selector, IOExternalMethodArguments *a) {
    // 0.40.0: local users also get the native VM/push selectors 11..16 (user VA range only, see nvBind)
    // 0.43.0+: selector 17 is the NVMTL WindowServer surface mark (no context needed).
    // 0.45.0+: selector 19 is VK_EXT_external_memory_host user-page import (same local-user privilege).
    if (!fAdmin && (selector < 6 || (selector > 16 && selector != 17 && selector != 19) || selector == 10)) return kIOReturnNotPermitted;
    uint32_t c = 0;
    if (((selector >= 11 && selector <= 16) || selector == 19) && !(c = cid())) return kIOReturnNoResources;   // all contexts in use
    switch (selector) {
    case 0: {   // status: 5 valori (pascalctl 0.1) o 7 (0.2: firmware caricati, reset), nessun ingresso
        if (a->scalarInputCount != 0 || (a->scalarOutputCount != 5 && a->scalarOutputCount != 7) ||
            a->structureInputSize || a->structureOutputSize) return kIOReturnBadArgument;
        uint64_t out[7];
        fOwner->status7(out);
        for (uint32_t i = 0; i < a->scalarOutputCount; i++) a->scalarOutput[i] = out[i];
        return kIOReturnSuccess;
    }
    case 1: {   // test: 1 ingresso (id), 1 uscita (sequenza)
        if (a->scalarInputCount != 1 || a->scalarOutputCount != 1 || a->structureInputSize || a->structureOutputSize)
            return kIOReturnBadArgument;
        if (a->scalarInput[0] > 0xff) return kIOReturnBadArgument;
        return fOwner->runCommand((uint32_t)a->scalarInput[0], &a->scalarOutput[0]);
    }
    case 2: {   // fw: contenuto del file in ingresso (inline fino a 4 KB, oltre come descrittore); uscita slot, byte
        if (a->scalarInputCount != 0 || a->scalarOutputCount != 2 || a->structureOutputSize) return kIOReturnBadArgument;
        const uint8_t *src = nullptr; uint32_t len = 0; uint8_t *buf = nullptr;
        if (a->structureInputDescriptor) {
            IOMemoryDescriptor *md = a->structureInputDescriptor;
            uint64_t l = md->getLength();
            if (!l || l > kFwMaxSize) return kIOReturnBadArgument;
            buf = (uint8_t *)IOMalloc((vm_size_t)l);
            if (!buf) return kIOReturnNoMemory;
            if (md->prepare() != kIOReturnSuccess) { IOFree(buf, (vm_size_t)l); return kIOReturnVMError; }
            uint64_t got = md->readBytes(0, buf, l);
            md->complete();
            if (got != l) { IOFree(buf, (vm_size_t)l); return kIOReturnVMError; }
            src = buf; len = (uint32_t)l;
        } else {
            src = (const uint8_t *)a->structureInput; len = a->structureInputSize;
        }
        IOReturn r = fOwner->fwLoad(src, len, &a->scalarOutput[0]);
        a->scalarOutput[1] = len;
        if (buf) IOFree(buf, len);
        return r;
    }
    case 3: {   // reset: nessun ingresso, 1 uscita (contatore dei reset); dettagli in PS-reset-*
        if (a->scalarInputCount != 0 || a->scalarOutputCount != 1 || a->structureInputSize || a->structureOutputSize)
            return kIOReturnBadArgument;
        IOReturn r = fOwner->resetGpu();
        uint64_t out[7]; fOwner->status7(out);
        a->scalarOutput[0] = out[6];
        return r;
    }
    case 4: {   // wpr: pacchetto WPR in ingresso (descrittore oltre 4 KB); uscita: byte
        if (a->scalarInputCount != 0 || a->scalarOutputCount != 1 || a->structureOutputSize) return kIOReturnBadArgument;
        IOMemoryDescriptor *md = a->structureInputDescriptor;
        if (!md) return kIOReturnBadArgument;            // il pacchetto è sempre oltre 4 KB
        uint64_t l = md->getLength();
        if (!l || l > kAcrHalfMax) return kIOReturnBadArgument;
        uint8_t *buf = (uint8_t *)IOMalloc((vm_size_t)l);
        if (!buf) return kIOReturnNoMemory;
        IOReturn r = md->prepare();
        if (r == kIOReturnSuccess) {
            uint64_t got = md->readBytes(0, buf, l);
            md->complete();
            r = got == l ? fOwner->wprLoad(buf, (uint32_t)l) : kIOReturnVMError;
        }
        IOFree(buf, (vm_size_t)l);
        a->scalarOutput[0] = l;
        return r;
    }
    case 5: {   // acr-cfg: 1 ingresso (flag), 1 uscita (flag in uso)
        if (a->scalarInputCount != 1 || a->scalarOutputCount != 1 || a->structureInputSize || a->structureOutputSize)
            return kIOReturnBadArgument;
        if (a->scalarInput[0] & ~0x3ffull) return kIOReturnBadArgument;   // 0.46.39: consente bit 0x200 (pmuOrig)
        fOwner->setAcrCfg((uint32_t)a->scalarInput[0]);
        a->scalarOutput[0] = a->scalarInput[0];
        return kIOReturnSuccess;
    }
    case 6: {   // cp-apri: 2 uscite (stato della sessione, sequenza)
        if (a->scalarInputCount != 0 || a->scalarOutputCount != 2 || a->structureInputSize || a->structureOutputSize) return kIOReturnBadArgument;
        return fOwner->cpOpen(a->scalarOutput);
    }
    case 7: {   // cp-lancia: .pjob in ingresso (descrittore oltre 4 KB), byte di uscita, 4 valori
        if (a->scalarInputCount != 0 || a->scalarOutputCount != 4) return kIOReturnBadArgument;
        IOMemoryDescriptor *imd = a->structureInputDescriptor, *omd = a->structureOutputDescriptor;
        uint64_t il = imd ? imd->getLength() : a->structureInputSize, ol = omd ? omd->getLength() : a->structureOutputSize;
        if (il < 160 || il > 0x4011080 || ol > 0x4000000) return kIOReturnBadArgument;   // ol = 0 solo per lavori v4 (controllo in cpRun)
        if (!imd && !a->structureInput) return kIOReturnBadArgument;
        if (!omd && !a->structureOutput && ol) return kIOReturnBadArgument;
        if (imd && imd->prepare() != kIOReturnSuccess) return kIOReturnVMError;
        if (omd && omd->prepare() != kIOReturnSuccess) { if (imd) imd->complete(); return kIOReturnVMError; }
        if (!omd && ol) bzero(a->structureOutput, (size_t)ol);
        IOReturn r = fOwner->cpRun((const uint8_t *)a->structureInput, imd, il, (uint8_t *)a->structureOutput, omd, ol, a->scalarOutput);
        if (omd) omd->complete();
        if (imd) imd->complete();
        return r;
    }
    case 8: {   // cp-chiudi: 1 uscita (stato della sessione)
        if (a->scalarInputCount != 0 || a->scalarOutputCount != 1 || a->structureInputSize || a->structureOutputSize) return kIOReturnBadArgument;
        return fOwner->cpClose(a->scalarOutput, fAdmin, fCid == 0xffffffffu ? 0 : fCid);
    }
    case 9: {   // cp-stato: 4 uscite
        if (a->scalarInputCount != 0 || a->scalarOutputCount != 4 || a->structureInputSize || a->structureOutputSize) return kIOReturnBadArgument;
        fOwner->cpStatus(a->scalarOutput);
        return kIOReturnSuccess;
    }
    case 10: {  // reg-leggi (0.30.0): 2 ingressi (offset, parole 1..1024), struttura in uscita di 4*parole byte, 1 uscita (parole)
        if (a->scalarInputCount != 2 || a->scalarOutputCount != 1 || a->structureInputSize || a->structureInputDescriptor ||
            a->structureOutputDescriptor) return kIOReturnBadArgument;
        if (a->scalarInput[0] > 0xffffffffull || a->scalarInput[1] == 0 || a->scalarInput[1] > 1024) return kIOReturnBadArgument;
        uint32_t n = (uint32_t)a->scalarInput[1];
        if (!a->structureOutput || a->structureOutputSize != 4 * n) return kIOReturnBadArgument;
        IOReturn r = fOwner->regRead((uint32_t)a->scalarInput[0], n, (uint32_t *)a->structureOutput);
        a->scalarOutput[0] = r == kIOReturnSuccess ? n : 0;
        return r;
    }
    // 0.40.0 (P4): native VM + push buffers
    case 11: {  // bo-alloc: size, flags -> handle, size
        if (a->scalarInputCount != 2 || a->scalarOutputCount != 2 || a->structureInputSize || a->structureOutputSize ||
            a->structureInputDescriptor || a->structureOutputDescriptor) return kIOReturnBadArgument;
        return fOwner->nvBoAlloc(c, a->scalarInput[0], a->scalarInput[1], a->scalarOutput);
    }
    case 12: {  // bo-free: handle
        if (a->scalarInputCount != 1 || a->scalarOutputCount != 0 || a->structureInputSize || a->structureOutputSize ||
            a->structureInputDescriptor || a->structureOutputDescriptor) return kIOReturnBadArgument;
        return fOwner->nvBoFree(c, a->scalarInput[0]);
    }
    case 13: {  // vm-bind: handle, bo offset, va, size [, PTE kind (0.41.0)]
        if ((a->scalarInputCount != 4 && a->scalarInputCount != 5) || a->scalarOutputCount != 0 || a->structureInputSize ||
            a->structureOutputSize || a->structureInputDescriptor || a->structureOutputDescriptor) return kIOReturnBadArgument;
        return fOwner->nvBind(c, a->scalarInput[0], a->scalarInput[1], a->scalarInput[2], a->scalarInput[3],
                              a->scalarInputCount == 5 ? a->scalarInput[4] : 0);
    }
    case 14: {  // vm-unbind: va, size
        if (a->scalarInputCount != 2 || a->scalarOutputCount != 0 || a->structureInputSize || a->structureOutputSize ||
            a->structureInputDescriptor || a->structureOutputDescriptor) return kIOReturnBadArgument;
        return fOwner->nvUnbind(c, a->scalarInput[0], a->scalarInput[1]);
    }
    case 15: {  // push-submit: inline array of {va, ndw, flags} -> seq
        if (a->scalarInputCount != 0 || a->scalarOutputCount != 1 || a->structureOutputSize || a->structureInputDescriptor ||
            a->structureOutputDescriptor || !a->structureInput) return kIOReturnBadArgument;
        return fOwner->nvSubmit(c, a->structureInput, a->structureInputSize, a->scalarOutput);
    }
    case 16: {  // push-wait: seq, timeout ms -> status
        if (a->scalarInputCount != 2 || a->scalarOutputCount != 1 || a->structureInputSize || a->structureOutputSize ||
            a->structureInputDescriptor || a->structureOutputDescriptor) return kIOReturnBadArgument;
        return fOwner->nvWait(c, a->scalarInput[0], a->scalarInput[1], a->scalarOutput);
    }
    case 17: {  // surface-gpu-mark (NVMTL WindowServer kernel waits): surface id, pending (0/1) -> status 0
        if (a->scalarInputCount != 2 || a->scalarOutputCount != 1 || a->structureInputSize || a->structureOutputSize ||
            a->structureInputDescriptor || a->structureOutputDescriptor) return kIOReturnBadArgument;
        if (a->scalarInput[0] > 0xffffffffull || a->scalarInput[1] > 1) return kIOReturnBadArgument;
        if (a->scalarInput[0] == 0) {   // probe: 0 = kernel waits available, 1 = off
            a->scalarOutput[0] = gPgaSurfOn ? 0 : 1;
            return kIOReturnSuccess;
        }
        if (gPgaSurfOn) pgaSurfMark((uint32_t)a->scalarInput[0], a->scalarInput[1] != 0);
        a->scalarOutput[0] = 0;
        return kIOReturnSuccess;
    }
    case 18: {  // V6.6: PMU 580 LS RTOS control (admin-only): op, arg -> 4 u64 outputs
        if (!fAdmin) return kIOReturnNotPrivileged;
        if (a->scalarInputCount != 2 || a->scalarOutputCount != 4 || a->structureInputSize || a->structureOutputSize ||
            a->structureInputDescriptor || a->structureOutputDescriptor) return kIOReturnBadArgument;
        return fOwner->pmu580Op((uint32_t)a->scalarInput[0], (uint32_t)a->scalarInput[1], a->scalarOutput);
    }
    case 19: {  // V6.23: bo-import-host (VK_EXT_external_memory_host): host_ptr, size, flags -> handle, size
        if (a->scalarInputCount != 3 || a->scalarOutputCount != 2 || a->structureInputSize || a->structureOutputSize ||
            a->structureInputDescriptor || a->structureOutputDescriptor) return kIOReturnBadArgument;
        return fOwner->nvBoImportHost(c, fTask, a->scalarInput[0], a->scalarInput[1], a->scalarInput[2], a->scalarOutput);
    }
    default:
        return kIOReturnUnsupported;
    }
}

// NVMTL's WindowServer kernel-waits path (surface marks): WindowServer's commit marks the surfaces its composite
// writes pending here, NVMTL's completion thread releases them when the GPU has finished (and the surfaces are
// published). PG106Accel's display worker waits on a surface before reading it, so WindowServer's own thread no
// longer waits in commitAndWaitUntilSubmitted for every composite. Mirrors NVAccel's nvSurfMark/nvSurfWaitReady.
struct PgaSurfPending { uint32_t id; uint32_t seq; uint32_t refs; };
static PgaSurfPending gPgaSurfPend[32];
static uint32_t gPgaSurfSeq;
static IOLock *gPgaSurfLock;
static IOLock *pgaSurfLock() {
    if (!gPgaSurfLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gPgaSurfLock)) IOLockFree(l);
    }
    return gPgaSurfLock;
}
static void pgaSurfMark(uint32_t id, bool pending) {
    IOLock *l = pgaSurfLock();
    if (!l || !id) return;
    IOLockLock(l);
    unsigned slot = 32, oldest = 0;
    for (unsigned i = 0; i < 32; i++) {
        if (gPgaSurfPend[i].id == id) { slot = i; break; }
        if (slot == 32 && !gPgaSurfPend[i].id) slot = i;
        if (gPgaSurfPend[i].seq < gPgaSurfPend[oldest].seq) oldest = i;
    }
    if (pending) {
        if (slot == 32) slot = oldest;   // 32 surfaces in flight at once is not a compositor; reuse the oldest
        // NVMTLEventSync counts overlapping command-buffer holders in userspace (NSCountedSet) and sends a
        // single release (pending=false) when the last holder finishes. Keep one idempotent pending bit per
        // surface here so overlapping commits never leak refs and stall pgaSurfWait() for 100 ms.
        gPgaSurfPend[slot].id = id;
        gPgaSurfPend[slot].refs = 1;
        gPgaSurfPend[slot].seq = ++gPgaSurfSeq;
    } else if (slot < 32 && gPgaSurfPend[slot].id == id) {
        gPgaSurfPend[slot].id = 0;
        gPgaSurfPend[slot].refs = 0;
        IOLockWakeup(l, gPgaSurfPend, false);
    }
    IOLockUnlock(l);
}
static uint32_t pgaPcieCap(IOPCIDevice *d) {
    if (!d) return 0;
    uint8_t p = d->configRead8(0x34) & 0xfcu;
    for (int i = 0; i < 48 && p >= 0x40; i++) {
        if (d->configRead8(p) == 0x10) return p;
        p = d->configRead8(p + 1) & 0xfcu;
    }
    return 0;
}
static inline uint32_t pgaMmioRd32(volatile uint8_t *m, uint32_t off) { return *(volatile uint32_t *)(m + off); }
static inline void pgaMmioWr32(volatile uint8_t *m, uint32_t off, uint32_t v) { *(volatile uint32_t *)(m + off) = v; }
static uint32_t pgaTryPcie3(IOPCIDevice *pci, IOService *svc, volatile uint8_t *mmio, uint32_t mmioLen) {
    uint32_t on = 0;
    if (!pci) return 0;
    (void)PE_parse_boot_argn("pga_pcie3", &on, sizeof on);
    if (svc) { if (OSNumber *n = OSNumber::withNumber((uint64_t)on, 32)) { svc->setProperty("PS-pcie-on", n); n->release(); } }
    if (!on) return 0;
    const uint32_t cap = pgaPcieCap(pci);
    if (!cap) return 0;
    const uint32_t caps = pci->configRead32(cap + 0x0c);
    const uint32_t caps2 = pci->configRead32(cap + 0x2c);
    const uint16_t st = pci->configRead16(cap + 0x12);
    const uint16_t ctl2 = pci->configRead16(cap + 0x30);
    if (svc) { if (OSNumber *n = OSNumber::withNumber((uint64_t)st, 32)) { svc->setProperty("PS-pcie-st0", n); n->release(); } }
    if (svc) { if (OSNumber *n = OSNumber::withNumber((uint64_t)ctl2, 32)) { svc->setProperty("PS-pcie-ctl2-0", n); n->release(); } }
    if ((caps & 0xfu) < 3) return 0;
    if (caps2 && !(caps2 & 0x08u)) return 0;
    if ((st & 0xfu) >= 3) {
        const uint32_t cur = (uint32_t)((st & 0xfu) | ((st & 0x3f0u) << 4));
        if (svc) { if (OSNumber *n = OSNumber::withNumber((uint64_t)cur, 32)) { svc->setProperty("PS-pcie-link", n); n->release(); } }
        return cur;
    }
    // Climb to the upstream root port (an Intel IOPCIDevice ancestor with its own PCIe capability).
    IOPCIDevice *rp = nullptr; uint32_t rpcap = 0;
    uint32_t rpv = 0, rpptr = 0;
    IOService *p1 = OSDynamicCast(IOService, pci->getParentEntry(gIOServicePlane));
    IOService *p2 = p1 ? OSDynamicCast(IOService, p1->getParentEntry(gIOServicePlane)) : nullptr;
    IOPCIDevice *cand = OSDynamicCast(IOPCIDevice, p2);
    if (cand) {
        rpv = cand->configRead32(0);
        rpptr = cand->configRead8(0x34);
        rpcap = pgaPcieCap(cand);
        if (rpcap) rp = cand;
    }
    if (svc) {
        if (rpptr || rpv) {
            if (OSNumber *n = OSNumber::withNumber((uint64_t)rpv, 32)) { svc->setProperty("PS-pcie-rp-vendor", n); n->release(); }
            if (OSNumber *n = OSNumber::withNumber((uint64_t)(rpptr | (rpcap << 8) | (rp ? 0x10000u : 0u)), 32)) { svc->setProperty("PS-pcie-rp-probe", n); n->release(); }
        }
    }
    if (rp) {
        const uint32_t rpcaps = rp->configRead32(rpcap + 0x0c);
        const uint16_t rst = rp->configRead16(rpcap + 0x12);
        if (svc) { if (OSNumber *n = OSNumber::withNumber((uint64_t)rst, 32)) { svc->setProperty("PS-pcie-rp-st0", n); n->release(); } }
        if ((rpcaps & 0xfu) < 3) return 0;
        const uint16_t rctl2 = rp->configRead16(rpcap + 0x30);
        rp->configWrite16(rpcap + 0x30, (uint16_t)((rctl2 & ~0x000fu) | 0x0003u));
    }
    pci->configWrite16(cap + 0x30, (uint16_t)((ctl2 & ~0x000fu) | 0x0003u));
    // Nouveau gk104/gp107 GPU-side PCIe Gen3 transition (NV_XP 0x8c1c0 / 0x8b8c0 / 0x8c040):
    // Pascal locks its own LTSSM target speed to Gen1 after cold boot/devinit until 0x8c040 triggers 8.0 GT/s.
    if (mmio && mmioLen >= 0x90000u) {
        const uint32_t xpCap = pgaMmioRd32(mmio, 0x8c1c0u);
        const uint32_t xp0 = pgaMmioRd32(mmio, 0x8c040u);
        if (svc) {
            if (OSNumber *n = OSNumber::withNumber((uint64_t)xpCap, 32)) { svc->setProperty("PS-pcie-xp-8c1c0", n); n->release(); }
            if (OSNumber *n = OSNumber::withNumber((uint64_t)xp0, 32)) { svc->setProperty("PS-pcie-xp-8c040", n); n->release(); }
        }
        if ((xpCap & 0x4u) && (xpCap & 0x300000u) == 0u) {
            if ((xpCap & 0x30000u) != 0x30000u) {
                pgaMmioWr32(mmio, 0x8c1c0u, (xpCap & ~0x30000u) | 0x30000u);
            }
            const uint32_t oldDl = pgaMmioRd32(mmio, 0x8b8c0u);
            pgaMmioWr32(mmio, 0x8b8c0u, oldDl | 0x4u);
            bool idle = false;
            for (int t = 0; t < 200; t++) {
                if ((pgaMmioRd32(mmio, 0x8c040u) & 0x1fu) == 0u) { idle = true; break; }
                IOSleep(1);
            }
            if (idle) {
                uint32_t v = pgaMmioRd32(mmio, 0x8c040u) & ~0xc0000u; // 0x00000 = 8.0 GT/s (Gen3)
                pgaMmioWr32(mmio, 0x8c040u, v);
                pgaMmioWr32(mmio, 0x8c040u, v | 0x1u);                 // trigger LTSSM link speed change
                for (int t = 0; t < 100; t++) {
                    if ((pgaMmioRd32(mmio, 0x8c040u) & 0x1fu) == 0u) break;
                    IOSleep(2);
                }
            }
            pgaMmioWr32(mmio, 0x8b8c0u, oldDl);
            const uint32_t xpAfter = pgaMmioRd32(mmio, 0x8c040u);
            if (svc) { if (OSNumber *n = OSNumber::withNumber((uint64_t)xpAfter, 32)) { svc->setProperty("PS-pcie-xp-after", n); n->release(); } }
        }
    }
    if (rp && (pci->configRead16(cap + 0x12) & 0xfu) < 3u) {
        for (int t = 0; t < 20 && (rp->configRead16(rpcap + 0x12) & 0x0800u); t++) IOSleep(5);
        rp->configWrite16(rpcap + 0x10, (uint16_t)(rp->configRead16(rpcap + 0x10) | 0x0020u));
        IOSleep(10);
        for (int t = 0; t < 40 && (rp->configRead16(rpcap + 0x12) & 0x0800u); t++) IOSleep(5);
        IOSleep(20);
    }
    const uint16_t st3 = pci->configRead16(cap + 0x12);
    const uint32_t res = (uint32_t)((st3 & 0xfu) | ((st3 & 0x3f0u) << 4));
    if (svc) { if (OSNumber *n = OSNumber::withNumber((uint64_t)res, 32)) { svc->setProperty("PS-pcie-link", n); n->release(); } }
    if (rp && svc) {
        const uint16_t rst3 = rp->configRead16(rpcap + 0x12);
        const uint32_t rres = (uint32_t)((rst3 & 0xfu) | ((rst3 & 0x3f0u) << 4));
        if (OSNumber *n = OSNumber::withNumber((uint64_t)rres, 32)) { svc->setProperty("PS-pcie-rp-link", n); n->release(); }
    }
    return res;
}
static uint64_t gPgaPresentedMask;
static IOService *gPgaPresentMaskSvc;
static uint32_t gPgaPresentedIds[32];
static uint32_t gPgaPresentedNext;
static void pgaPresentedNote(uint32_t id) {
    if (!id) return;
    bool addedMask = false;
    if (id < 64) {
        const uint64_t bit = 1ull << id;
        if (!(__atomic_fetch_or(&gPgaPresentedMask, bit, __ATOMIC_RELAXED) & bit)) {
            addedMask = true;
            const uint64_t m = __atomic_load_n(&gPgaPresentedMask, __ATOMIC_RELAXED);
            if (gPgaPresentMaskSvc) {
                if (OSNumber *n = OSNumber::withNumber(m, 64)) { gPgaPresentMaskSvc->setProperty("PS-presented-mask", n); n->release(); }
            }
        }
    }
    IOLock *l = pgaSurfLock();
    if (l) {
        bool found = false;
        IOLockLock(l);
        for (unsigned i = 0; i < 32; i++) if (gPgaPresentedIds[i] == id) { found = true; break; }
        if (!found) {
            gPgaPresentedIds[gPgaPresentedNext++ & 31u] = id;
            if (gPgaPresentMaskSvc) {
                if (OSData *d = OSData::withBytes(gPgaPresentedIds, sizeof gPgaPresentedIds)) {
                    gPgaPresentMaskSvc->setProperty("PS-presented-ids", d); d->release();
                }
            }
        }
        IOLockUnlock(l);
        if (!found || addedMask) IOLog("PascalGPU: presented surface %u (mask 0x%llx)\n", id, (unsigned long long)__atomic_load_n(&gPgaPresentedMask, __ATOMIC_RELAXED));
    }
}
static bool pgaSurfWait(uint32_t id, uint32_t timeout_ms) {
    if (id) pgaPresentedNote(id);
    IOLock *l = gPgaSurfLock;
    if (!l || !id) return true;
    if (timeout_ms == 0 || timeout_ms > 1000) timeout_ms = 100;
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeout_ms, kMillisecondScale, &deadline);
    bool ready = true;
    IOLockLock(l);
    for (;;) {
        unsigned i = 0;
        while (i < 32 && gPgaSurfPend[i].id != id) i++;
        if (i == 32) break;
        if (mach_absolute_time() >= deadline) { gPgaSurfPend[i].id = 0; gPgaSurfPend[i].refs = 0; ready = false; break; }
        IOLockSleepDeadline(l, gPgaSurfPend, deadline, THREAD_UNINT);
    }
    IOLockUnlock(l);
    return ready;
}

// 0.40.0: CPU mapping of a BO, type = handle (IOConnectMapMemory64); the caller releases the descriptor
IOReturn PascalGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    if (!fOwner || !enter()) return kIOReturnNotAttached;
    IOReturn r = memFor(type, options, memory);
    leave();
    return r;
}

IOReturn PascalGPUUserClient::memFor(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    if (!fOwner || !fClaimed || !options || !memory) return kIOReturnNotAttached;
    const uint32_t c = fCid;                                // only BOs this connection allocated
    IOMemoryDescriptor *md = c ? fOwner->nvBoMemory(c, type) : nullptr;
    if (!md) return kIOReturnBadArgument;
    *options = 0;
    *memory = md;
    return kIOReturnSuccess;
}

IOService *PascalGPU::probe(IOService *provider, SInt32 *score) {
    if (!bootFlag("-ppost")) return nullptr;    // senza -ppost lascia il dispositivo a PascalProbe
    return IOService::probe(provider, score);
}

bool PascalGPU::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) return false;
    fPci->retain();
    setProperty("PS-version", "0.46.40-v7.1.11-gtx1050");
    { uint32_t hi = 1; if (PE_parse_boot_argn("pga_hostimport", &hi, sizeof hi)) gPgaHostImportOn = hi ? 1 : 0;
      if (gPgaHostImportOn) setProperty("PS-host-import", "Yes"); }
    { uint32_t hc = 16; if (PE_parse_boot_argn("pga_hwch", &hc, sizeof hc)) {
          if (hc < 1) hc = 1; else if (hc > kNvMaxHwCh) hc = kNvMaxHwCh;
          gPgaHwCh = hc;
      }
      put32("PS-hw-channels", gPgaHwCh); }
    put32("PS-ptop-nvdec", 0);
    put32("PS-nv-fault-count", 0);
    gPgaPresentMaskSvc = this;
    if (OSNumber *pm = OSNumber::withNumber((uint64_t)0, 64)) { setProperty("PS-presented-mask", pm); pm->release(); }
    { uint32_t on = 1; if (PE_parse_boot_argn("pga_surfwait", &on, sizeof on)) gPgaSurfOn = on ? 1 : 0;
      setProperty("PS-surface-gpu-marks", gPgaSurfOn ? "on" : "off"); }
    setProperty("IOUserClientClass", "PascalGPUUserClient");   // 0.13.0: pascalctl
    // Truthful PCI-backed registration; this does not claim IOAccelerator or Metal support.
    uint32_t pciId = fPci->configRead32(0x00);
    uint32_t pciRev = fPci->configRead32(0x08) & 0xffu;
    uint32_t pciSub = fPci->configRead32(0x2c);
    uint32_t bar0 = fPci->configRead32(kIOPCIConfigBaseAddress0);
    uint32_t bar1 = fPci->configRead32(kIOPCIConfigBaseAddress1);
    put32("PS-pci-vendor-device", pciId);
    put32("PS-pci-revision", pciRev);
    put32("PS-pci-subsystem", pciSub);
    put32("PS-pci-bar0", bar0);
    put32("PS-pci-bar1", bar1);
    setProperty("PS-hardware-registration", "PCI-backed; acceleration unavailable");
    const bool mx350 = pciId == 0x1c9410deu;
    uint32_t enable1c91 = 1;
    (void)PE_parse_boot_argn("pga_1c91", &enable1c91, sizeof enable1c91);
    fGtx1050 = (pciId == 0x1c9110deu) && enable1c91 != 0;
    if (fGtx1050) { fTpcNr[0] = 3; fTpcNr[1] = 3; }
    // 0.46.40: use the third GiB of VRAM on GTX 1050 3GB (arena 1760 -> 2752 MiB); pga_vram3g=0 restores the 2 GiB layout.
    uint32_t enableVram3g = 1;
    (void)PE_parse_boot_argn("pga_vram3g", &enableVram3g, sizeof enableVram3g);
    fVram3g = fGtx1050 && enableVram3g != 0;
    if (fVram3g) fNvVramChunks = kNvVramChunks;
    setProperty("PS-1c91-mode", fGtx1050 ? "Yes" : (pciId == 0x1c9110deu ? "No (pga_1c91=0)" : "n/a"));
    setProperty("PS-pci-identity", fGtx1050 ? "10de:1c91" : (mx350 ? "10de:1c94" : (pciId == 0x1c8d10deu ? "10de:1c8d" : "unexpected")));
    setProperty("PS-topology-source", fGtx1050 ? "GTX 1050 3GB GP107: 2 GPC, GPC0=3 TPC, GPC1=3 TPC (6 SM)" :
                                               "live Lenovo baseline: GPC0=3,TPC=2; GPC1=2,TPC=3");
    // Publish truthful human-readable identification on the PCI provider so
    // System Information can show the actual GP107 GTX 1050 device.  These
    // labels do not register IOAccelerator/Metal or claim display ownership.
    if (mx350 || pciId == 0x1c8d10deu || fGtx1050) {
        const char *model = fGtx1050 ? "NVIDIA GeForce GTX 1050 3GB" : (mx350 ? "NVIDIA GeForce MX350" : "NVIDIA GeForce GTX 1050");
        const char *chip = fGtx1050 ? "NVIDIA GeForce GTX 1050 3GB (GP107, 3 GiB)" : (mx350 ? "NVIDIA GeForce MX350 (GP107, 2 GiB)" : "NVIDIA GeForce GTX 1050 (GP107)");
        const uint32_t vramMb = fGtx1050 ? 3072u : (mx350 ? 2048u : 4096u);
        fPci->setProperty("model", model);
        fPci->setProperty("vendor", "NVIDIA");
        fPci->setProperty("device_type", "GPU");
        fPci->setProperty("chipset-model", chip);
        if (OSNumber *vram = OSNumber::withNumber(vramMb, 32)) {
            fPci->setProperty("VRAM,totalMB", vram);
            vram->release();
        }
        fPci->setProperty("PS-pci-model-source", fGtx1050 ? "PCI 10de:1c91; Lenovo subsystem 17aa:3ff3; 3 GiB" :
                                                        (mx350 ? "PCI 10de:1c94; subsystem 1d72:0010; 2 GiB" : "PCI 10de:1c8d; Lenovo subsystem 17aa:38ec"));
        setProperty("PS-model", model);
        setProperty("PS-chipset", "GP107");
        put32("PS-vram-total-mb", vramMb);
        put32("PS-vram-arena-mb", (uint32_t)(((uint64_t)fNvVramChunks * kNvVramChunk) >> 20));
        setProperty("PS-vram3g-mode", fVram3g ? "Yes (2752 MiB arena, 3072 MiB reported)" : "No (1760 MiB arena)");
        put32("PS-gpc-count", 2);
        put32("PS-tpc-count", fGtx1050 ? 6 : 5);
    }
    fCmdLock = IOLockAlloc();
    PSLOG("avvio su macOS kernel %d.%d", version_major, version_minor);

    fPci->setMemoryEnable(true);
    fPci->setBusMasterEnable(true);
    fBar0 = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    if (fBar0) { fMmio = (volatile uint8_t *)fBar0->getVirtualAddress(); fBar0Len = (uint32_t)fBar0->getLength(); }

    uint32_t boot0 = rd32(NV_PMC_BOOT_0);
    uint32_t t0 = rd32(NV_PTIMER_TIME_0); IODelay(1000); uint32_t t1 = rd32(NV_PTIMER_TIME_0);
    if (((boot0 >> 20) & 0x1FF) != 0x137 || t0 == t1) {
        PSLOG("GPU non pronta o non GP107 (PMC_BOOT_0 0x%08x): mi fermo", boot0);
        setProperty("PS-result", "gpu non pronta");
    } else {
        report("prima");
        if (rd32(NV_DEVINIT_STATUS) & 0x2) {
            PSLOG("POST già eseguito: non faccio niente");
            setProperty("PS-result", "gia postata");
        } else if (!readVbios()) {
            setProperty("PS-result", "vbios non leggibile");
        } else if (runDevinit()) {
            if (!bootFlag("-ppostnopreos")) runPreOs();
            report("dopo");
        } else {
            report("dopo");
        }
    }
    if (rd32(NV_DEVINIT_STATUS) & 0x2) {
        reportFifo(); probeBar1(); grRecon(); scrubTest();
        // V6.11f: Early-boot VBIOS native P3 2505 MHz DRAMPLL MCLK (fbv=1), auto-fallback to P5 810 MHz if train fails; -ppostnomclk disables
        if (!bootFlag("-ppostnomclk") && fRom && (!fGtx1050 || bootFlag("-ppostmclk"))) {
            uint64_t mclkOut[4] = { 0, 0, 0, 0 };
            if (pmu580MclkControl(2505u, mclkOut) != kIOReturnSuccess) {
                (void)pmu580MclkControl(810u, mclkOut);
            }
        }
        pmu580ReadTelemetry();
        setProperty("PG106KifABI", (uint64_t)0x00010000ull, 32);
    }
    // 0.14.0: la VBIOS resta in memoria per pascalctl reset (liberata in stop)
    PMinit();
    provider->joinPMtree(this);
    static IOPMPowerState kPsPowerStates[2] = {
        { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    registerPowerDriver(this, kPsPowerStates, 2);
    put32("PS-s3-wake-count", 0);
    registerService();
    (void)pgaTryPcie3(fPci, this, fMmio, fBar0Len);
    return true;    // resta caricato, così le proprietà si leggono con ioreg
}

IOReturn PascalGPU::setPowerState(unsigned long ordinal, IOService *whatDevice) {
    (void)whatDevice;
    if (!fCmdLock || !fPci || !fMmio) return kIOPMAckImplied;
    if (ordinal == 0) {
        IOLockLock(fCmdLock);
        if (!fSleeping) {
            PSLOG("PM: entering S3 sleep");
            if (fPmu580Ready) {
                // Cleanly detach 580 PMU LS RTOS before D3 power-gate
                uint8_t detachRpc[20] = {};
                pmu580_rpc_hdr_init((pmu580_rpc_hdr *)detachRpc, PMU580_UNIT_INIT_DGPU, PMU580_INIT_DGPU_RPC_DETACH, 0);
                uint8_t st = 0xff;
                (void)pmu580Rpc(0, PMU580_UNIT_INIT_DGPU, PMU580_INIT_DGPU_RPC_DETACH, 0, detachRpc, sizeof(detachRpc), false, &st);
            }
            fSleeping = true;
            fPmu580Ready = false;
            fMclkBanksInited = false;
            fMclkPatramLoaded = false;
            fMclkInDrampll = false;
            fMclkHigh200 = 0;
            fPraminWin = 0xffffffffu;
            setProperty("PS-pmu580-ready", "No");
            setProperty("PS-nafll-lut-ready", "No");
        }
        IOLockUnlock(fCmdLock);
        return kIOPMAckImplied;
    }

    if (!fSleeping) return kIOPMAckImplied; // ignore initial boot power-on callback
    IOLockLock(fCmdLock);
    PSLOG("PM: waking from S3 sleep");
    fPci->setMemoryEnable(true);
    fPci->setBusMasterEnable(true);
    uint32_t boot0 = 0xffffffffu;
    for (int i = 0; i < 40; i++) {
        boot0 = rd32(NV_PMC_BOOT_0);
        if (boot0 != 0xffffffffu && ((boot0 >> 20) & 0x1ffu) == 0x137u) break;
        IOSleep(5);
    }
    if (boot0 != 0xffffffffu && ((boot0 >> 20) & 0x1ffu) == 0x137u) {
        if (!(rd32(NV_DEVINIT_STATUS) & 0x2u) && fRom) {
            if (runDevinit() && !bootFlag("-ppostnopreos")) runPreOs();
        }
        (void)pgaTryPcie3(fPci, this, fMmio, fBar0Len);
        if (!bootFlag("-ppostnomclk") && fRom && (rd32(NV_DEVINIT_STATUS) & 0x2u) && (!fGtx1050 || bootFlag("-ppostmclk"))) {
            uint64_t mclkOut[4] = {};
            if (pmu580MclkControl(2505u, mclkOut) != kIOReturnSuccess)
                (void)pmu580MclkControl(810u, mclkOut);
        }
        uint64_t pmuOut[4] = {};
        if (pmu580Boot(pmuOut) == kIOReturnSuccess) {
            uint64_t nafOut[4] = {};
            (void)pmu580NafllInit(nafOut);
        }
        pmu580ReadTelemetry();
        fS3WakeCount++;
        put32("PS-s3-wake-count", fS3WakeCount);
        PSLOG("PM: S3 wake complete (#%u, boot0=0x%08x, pmu=%d)", fS3WakeCount, boot0, fPmu580Ready ? 1 : 0);
    } else {
        PSLOG("PM: S3 wake GPU not responsive (boot0=0x%08x)", boot0);
    }
    fSleeping = false;
    IOLockUnlock(fCmdLock);
    return kIOPMAckImplied;
}

// GP107 native PG106KifABI v1.0 (VRAM allocator + INFO).
// Intentionally exposes CAP_VRAM only (not CAP_BAR1/CAP_VM/CAP_COPY) so PG106Accel does not
// attempt to flip the single-buffer Intel NMIntelFB scanout pipe to a discrete VRAM offset.
namespace {
constexpr uint32_t kPgkAbi = 0x00010000u;
constexpr uint32_t kPgkCapVram = (1u << 0);
struct PgkInfo {
    uint32_t abi, size, caps, ready;
    uint64_t vram_bytes, vram_avail_bytes;
    uint64_t bar1_phys, bar1_bytes, bar1_avail_bytes;
    uint64_t va_base, va_bytes;
    uint32_t page_bytes, pad0;
};
struct PgkVram {
    uint32_t abi, size;
    uint64_t bytes, align;
    uint32_t flags, pad0;
    uint64_t handle, vram_offset, actual_bytes;
    uint64_t bar1_phys, kva, gpu_va, cookie;
};
struct PgkSurfWait {
    uint32_t abi, size;
    uint32_t surface_id, timeout_ms, result, pad0;
};
struct PgkNewUc {
    uint32_t abi, size;
    task_t owningTask;
    void *securityID;
    uint32_t type, pad0;
    IOUserClient *outClient;
};
inline bool pgkAbiOk(uintptr_t theirs) {
    return ((theirs >> 16) == 1u) && ((theirs & 0xffffu) == 0u);
}
inline bool pgkStrEq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
} // namespace

IOReturn PascalGPU::callPlatformFunction(const OSSymbol *fn, bool waitForFunction,
                                         void *p1, void *p2, void *p3, void *p4) {
    if (!fn) return IOService::callPlatformFunction(fn, waitForFunction, p1, p2, p3, p4);
    const char *name = fn->getCStringNoCopy();
    if (!name || strncmp(name, "org.helios300.pg106.kif.", 24) != 0)
        return IOService::callPlatformFunction(fn, waitForFunction, p1, p2, p3, p4);
    if (!p1 || !pgkAbiOk((uintptr_t)p2)) return kIOReturnUnsupported;

    if (pgkStrEq(name, "org.helios300.pg106.kif.info")) {
        auto *r = (PgkInfo *)p1;
        if (r->size < sizeof(PgkInfo) || !pgkAbiOk(r->abi)) return kIOReturnBadArgument;
        const bool ready = fMmio && (rd32(NV_DEVINIT_STATUS) & 0x2);
        const uint64_t total = (uint64_t)fNvVramChunks * kNvVramChunk;   // arena bytes (1760 MiB on 2 GiB parts, 2752 MiB on 3 GiB parts)
        const uint64_t phys = fVram3g ? (3ull << 30) : total;             // "all of VRAM": report the 3 GiB physical total on GTX 1050 3GB
        r->abi = kPgkAbi;
        r->caps = ready ? kPgkCapVram : 0u;
        r->ready = ready ? 1u : 0u;
        r->vram_bytes = phys;
        r->vram_avail_bytes = (fNvVramTotal < total) ? (total - fNvVramTotal) : 0ull;
        r->bar1_phys = 0; r->bar1_bytes = 0; r->bar1_avail_bytes = 0;
        if (fPci) {
            if (IODeviceMemory *m1 = fPci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress1)) {
                r->bar1_phys = m1->getPhysicalAddress();
                r->bar1_bytes = m1->getLength();
            }
        }
        r->va_base = 0; r->va_bytes = 0;
        r->page_bytes = 4096u; r->pad0 = 0;
        return kIOReturnSuccess;
    }

    if (pgkStrEq(name, "org.helios300.pg106.kif.vram_alloc")) {
        auto *r = (PgkVram *)p1;
        if (r->size < sizeof(PgkVram) || !pgkAbiOk(r->abi) || !r->bytes) return kIOReturnBadArgument;
        if (!fCmdLock || !fMmio || !(rd32(NV_DEVINIT_STATUS) & 0x2)) return kIOReturnNotReady;
        r->abi = kPgkAbi;
        IOLockLock(fCmdLock);
        const uint32_t nchunks = (uint32_t)((r->bytes + kNvVramChunk - 1) / kNvVramChunk);
        const int start = nvVramAlloc(nchunks);
        if (start < 0) { IOLockUnlock(fCmdLock); return kIOReturnNoResources; }
        const uint64_t actual = (uint64_t)nchunks * kNvVramChunk;
        fNvVramTotal += actual;
        r->handle = (((uint64_t)nchunks) << 32) | (uint32_t)(start + 1);
        r->vram_offset = nvVramChunkPhys((uint32_t)start);
        r->actual_bytes = actual;
        r->bar1_phys = 0; r->kva = 0; r->gpu_va = 0;
        r->cookie = ++fNvKifCookie;
        IOLockUnlock(fCmdLock);
        return kIOReturnSuccess;
    }

    if (pgkStrEq(name, "org.helios300.pg106.kif.vram_free")) {
        auto *r = (PgkVram *)p1;
        if (r->size < sizeof(PgkVram) || !pgkAbiOk(r->abi)) return kIOReturnBadArgument;
        r->abi = kPgkAbi;
        if (!r->handle || !fCmdLock) return kIOReturnSuccess;
        const uint32_t start1 = (uint32_t)(r->handle & 0xffffffffu);
        const uint32_t nchunks = (uint32_t)(r->handle >> 32);
        if (!start1 || !nchunks) return kIOReturnBadArgument;
        IOLockLock(fCmdLock);
        nvVramFree(start1 - 1, nchunks);
        const uint64_t bytes = (uint64_t)nchunks * kNvVramChunk;
        fNvVramTotal = (fNvVramTotal >= bytes) ? (fNvVramTotal - bytes) : 0ull;
        IOLockUnlock(fCmdLock);
        return kIOReturnSuccess;
    }

    if (pgkStrEq(name, "org.helios300.pg106.kif.surface_wait")) {
        auto *r = (PgkSurfWait *)p1;
        if (r->size < sizeof(PgkSurfWait) || !pgkAbiOk(r->abi)) return kIOReturnBadArgument;
        r->abi = kPgkAbi;
        r->result = pgaSurfWait(r->surface_id, r->timeout_ms) ? 0u : 1u;
        return kIOReturnSuccess;
    }

    if (pgkStrEq(name, "org.helios300.pg106.kif.newuc")) {
        auto *r = (PgkNewUc *)p1;
        if (r->size < sizeof(PgkNewUc) || !pgkAbiOk(r->abi)) return kIOReturnBadArgument;
        r->abi = kPgkAbi;
        r->outClient = nullptr;
        auto *uc = OSTypeAlloc(IOAccelPascalBridge);
        if (!uc) return kIOReturnNoMemory;
        uc->setBridgeOwner(this);
        if (!uc->initWithTask(r->owningTask, r->securityID, r->type, nullptr)) {
            uc->release();
            return kIOReturnNotPrivileged;
        }
        r->outClient = uc;
        return kIOReturnSuccess;
    }

    return kIOReturnUnsupported;
}

// ===== V6.6: Read-only VIN/NAFLL/clock telemetry & opt-in PMU 580 LS RTOS engine =====
static constexpr uint32_t kPmuBase         = 0x0010a000u;
static constexpr uint32_t kPmu580InstBase  = 0x7F800000u; // 28 KiB: Inst + Pd3..Pd0 + Pt0 + Pt1 (above kNvVramEnd=0x7E000000, below fAcrBase=0x7FE00000)
static constexpr uint32_t kPmu580Inst      = kPmu580InstBase + 0x0000u;
static constexpr uint32_t kPmu580Pd3       = kPmu580InstBase + 0x1000u;
static constexpr uint32_t kPmu580Pd2       = kPmu580InstBase + 0x2000u;
static constexpr uint32_t kPmu580Pd1       = kPmu580InstBase + 0x3000u;
static constexpr uint32_t kPmu580Pd0       = kPmu580InstBase + 0x4000u;
static constexpr uint32_t kPmu580Pt0       = kPmu580InstBase + 0x5000u; // VA 0x04000000..0x041FFFFF (512 * 4 KiB)
static constexpr uint32_t kPmu580Pt1       = kPmu580InstBase + 0x6000u; // VA 0x04200000..0x0427FFFF (128 * 4 KiB)
static constexpr uint32_t kPmu580SsBase    = 0x7F880000u; // 0x280000 B (2.5 MiB) super_surface -> 0x7FAFFFFF
static constexpr uint64_t kPmu580SsVa      = 0x04000000ull;

void PascalGPU::pmu580ReadTelemetry() {
    if (!fMmio) return;
    // 1. VIN calibration fuses: BAR0 0x02164c..0x02166c (9 x u32, read-only)
    uint32_t vin[9];
    bool anyNonZero = false, anyNonFF = false;
    char vbuf[128]; uint32_t pos = 0;
    for (uint32_t i = 0; i < 9; i++) {
        vin[i] = rd32(0x02164cu + i * 4u);
        if (vin[i] != 0u) anyNonZero = true;
        if (vin[i] != 0xffffffffu) anyNonFF = true;
        pos += (uint32_t)snprintf(vbuf + pos, sizeof vbuf - pos, "%s%08x", i ? " " : "", vin[i]);
    }
    setProperty("PS-vin-cal-regs", vbuf);
    setProperty("PS-vin-cal-valid", (anyNonZero && anyNonFF) ? "Yes" : "No");

    // 2. NAFLL LUT status (read-only) & GPCPLL status registers
    const uint32_t lutCfg = rd32(PMU580_NAFLL_GPC_LUT_CFG_REG);
    const uint32_t lutCtl = rd32(PMU580_NAFLL_GPC_LUT_CTL_REG);
    put32("PS-nafll-lut-cfg", lutCfg);
    put32("PS-nafll-lut-ctl", lutCtl);
    setProperty("PS-nafll-lut-ready",
                (lutCfg == PMU580_NAFLL_GPC_LUT_CFG_EXPECT && (lutCtl & PMU580_NAFLL_GPC_LUT_EN_BIT)) ? "Yes" : "No");

    char cbuf[96];
    snprintf(cbuf, sizeof cbuf, "gpc_cfg=%08x gpc_coef=%08x gpc_sel=%08x pmu_ctl=%08x",
             rd32(0x137000u), rd32(0x137004u), rd32(0x137020u), rd32(kPmuBase + PMU580_FLCN_REG_CPUCTL));
    setProperty("PS-clk-gpcpll-regs", cbuf);

    // 3. V6.7: Read-only Vcore PWM (THERM_VID0_PWM) & GDDR5 MCLK PLL telemetry
    uint32_t vPer = 0, vDuty = 0, vPlm = 0;
    const uint32_t vUv = pmu580ReadVcoreUv(&vPer, &vDuty, &vPlm);
    put32("PS-vcore-uv", vUv);
    setProperty("PS-vcore-l0-writable", (vPlm != 0xffffffffu && (vPlm & 0x10u)) ? "Yes" : "No");
    char vpwm[96];
    snprintf(vpwm, sizeof vpwm, "per=%u duty=%u plm=%08x uv=%u", vPer, vDuty, vPlm, vUv);
    setProperty("PS-vcore-pwm", vpwm);

    char mbuf[128];
    snprintf(mbuf, sizeof mbuf, "ref=%08x coef=%08x div=%08x f0=%08x sel=%08x",
             rd32(0x132020u), rd32(0x132024u), rd32(0x137270u), rd32(0x1373f0u), rd32(0x1373f4u));
    setProperty("PS-mclk-regs", mbuf);

    // 4. V6.12b: Refresh live hardware temperature (BAR0 0x020460) even when GPU is idle
    const int tc = gpuTemp();
    if (tc >= 0 && tc != fNvLastTempC) {
        fNvLastTempC = tc;
        put32("PS-temp-c", (uint32_t)tc);
    }
}

uint32_t PascalGPU::pmu580ReadVcoreUv(uint32_t *outPeriod, uint32_t *outDuty, uint32_t *outPlm) {
    if (!fMmio) return 0;
    const uint32_t rawPer  = rd32(0x020340u);
    const uint32_t rawDuty = rd32(0x020344u);
    const uint32_t plm     = rd32(0x020384u);
    const uint32_t per  = (rawPer  == 0xffffffffu) ? 0u : (rawPer  & 0x7fffffffu);
    const uint32_t duty = (rawDuty == 0xffffffffu) ? 0u : (rawDuty & 0x7fffffffu);
    if (outPeriod) *outPeriod = per;
    if (outDuty)   *outDuty   = duty;
    if (outPlm)    *outPlm    = plm;
    if (!per || duty > per) return 0;
    // MX350 VBIOS PSV: base=300000 uV, scale=1000000 uV
    return (uint32_t)(300000ull + ((uint64_t)duty * 1000000ull) / (uint64_t)per);
}

IOReturn PascalGPU::pmu580SetVcoreUv(uint32_t targetUv, uint32_t *outAfterUv) {
    if (!fMmio) return kIOReturnNotReady;
    if (targetUv < 700000u || targetUv > 1050000u) return kIOReturnBadArgument;
    uint32_t per = 0, curDuty = 0, plm = 0;
    uint32_t curUv = pmu580ReadVcoreUv(&per, &curDuty, &plm);
    if (!per || per > 0x1fffu || plm == 0xffffffffu) return kIOReturnIOError;
    if (!(plm & 0x10u)) {
        if (!fPmu580Ready) {
            PSLOG("PMU580: THERM_VID0_PWM L0-locked (PLM=0x%08x) and PMU580 not ready; Vcore stays at %u uV", plm, curUv);
            if (outAfterUv) *outAfterUv = curUv;
            return kIOReturnNotPermitted;
        }
        uint32_t alignedUv = ((targetUv + 3125u) / 6250u) * 6250u;
        if (alignedUv < 700000u) alignedUv = 700000u;
        if (alignedUv > 1050000u) alignedUv = 1050000u;

        pmu580_volt_rail_get_voltage_rpc getRpc;
        pmu580_zero(&getRpc, sizeof(getRpc));
        pmu580_rpc_hdr_init(&getRpc.hdr, PMU580_UNIT_VOLT, PMU580_VOLT_RPC_RAIL_GET_VOLTAGE, 0x1bu);
        getRpc.rail_idx = 0u;
        uint8_t getSt = 0xff;
        IOReturn gr = pmu580Rpc(1, PMU580_UNIT_VOLT, PMU580_VOLT_RPC_RAIL_GET_VOLTAGE, 0x1bu, &getRpc, sizeof(getRpc), true, &getSt);
        if (gr != kIOReturnSuccess || getSt != 0u || getRpc.voltage_uv < 700000u || getRpc.voltage_uv > 1050000u) {
            PSLOG("PMU580: L2 VOLT RAIL_GET_VOLTAGE gate failed (kr=0x%x st=0x%x uv=%u)", gr, getSt, getRpc.voltage_uv);
            if (outAfterUv) *outAfterUv = curUv;
            return kIOReturnNotPermitted;
        }

        char l2Diag[128];
        snprintf(l2Diag, sizeof(l2Diag), "gate1=ok get_uv=%u target=%u", getRpc.voltage_uv, alignedUv);
        setProperty("PS-vcore-l2-last", l2Diag);

        uint32_t stepUv = ((curUv + 3125u) / 6250u) * 6250u;
        if (stepUv < 700000u) stepUv = 700000u;
        if (stepUv > 1050000u) stepUv = 1050000u;
        IOReturn sr = kIOReturnSuccess;
        while (stepUv != alignedUv) {
            if (stepUv < alignedUv) stepUv = (alignedUv - stepUv > 25000u) ? (stepUv + 25000u) : alignedUv;
            else                    stepUv = (stepUv - alignedUv > 25000u) ? (stepUv - 25000u) : alignedUv;
            pmu580_volt_set_voltage_rpc setRpc;
            pmu580_volt_set_voltage_init(&setRpc, PMU580_VOLT_RPC_SET_VOLTAGE, PMU580_VOLT_POLICY_CLIENT_VF_SEQ, 0u /* rail_idx=0 LOGIC */, stepUv);
            uint8_t setSt = 0xff;
            sr = pmu580Rpc(1, PMU580_UNIT_VOLT, PMU580_VOLT_RPC_SET_VOLTAGE, 0x1bu, &setRpc, sizeof(setRpc), true, &setSt);
            if (sr != kIOReturnSuccess || setSt != 0u) {
                PSLOG("PMU580: L2 VOLT SET_VOLTAGE failed at %u uV (kr=0x%x st=0x%x)", stepUv, sr, setSt);
                sr = sr ? sr : kIOReturnIOError;
                break;
            }
            IODelay(256);
            uint32_t chkUv = pmu580ReadVcoreUv();
            if (chkUv < 700000u || chkUv > 1060000u) {
                PSLOG("PMU580: L2 VOLT safety abort: readback %u uV out of [700..1060] mV", chkUv);
                sr = kIOReturnIOError;
                break;
            }
        }
        const uint32_t afterUv = pmu580ReadVcoreUv(&per, &curDuty, &plm);
        if (outAfterUv) *outAfterUv = afterUv;
        put32("PS-vcore-uv", afterUv);
        char pwmbuf[80];
        snprintf(pwmbuf, sizeof pwmbuf, "per=%u duty=%u plm=%08x uv=%u", per, curDuty, plm, afterUv);
        setProperty("PS-vcore-pwm", pwmbuf);
        snprintf(l2Diag, sizeof(l2Diag), "sr=0x%x get_uv=%u cur=%u target=%u after=%u duty=%u/%u", sr, getRpc.voltage_uv, curUv, alignedUv, afterUv, curDuty, per);
        setProperty("PS-vcore-l2-last", l2Diag);
        PSLOG("PMU580: L2 Vcore %u -> %u uV (target=%u duty=%u/%u sr=0x%x)", curUv, afterUv, alignedUv, curDuty, per, sr);
        if (sr != kIOReturnSuccess) return sr;
        const uint32_t diff = (afterUv > alignedUv) ? (afterUv - alignedUv) : (alignedUv - afterUv);
        return (diff <= 12500u) ? kIOReturnSuccess : kIOReturnIOError;
    }
    const uint32_t targetDuty = (uint32_t)((((uint64_t)(targetUv - 300000u) * (uint64_t)per) + 500000ull) / 1000000ull);
    if (targetDuty > per) return kIOReturnBadArgument;
    // Step smoothly in <=4-count (~25 mV) increments with 256 us settle per step
    uint32_t d = curDuty;
    while (d != targetDuty) {
        if (d < targetDuty) d = (targetDuty - d > 4u) ? (d + 4u) : targetDuty;
        else                d = (d - targetDuty > 4u) ? (d - 4u) : targetDuty;
        wr32(0x020344u, 0x80000000u | d);
        IODelay(256);
    }
    const uint32_t afterUv = pmu580ReadVcoreUv(&per, &curDuty, &plm);
    if (outAfterUv) *outAfterUv = afterUv;
    put32("PS-vcore-uv", afterUv);
    PSLOG("PMU580: Vcore PWM %u -> %u uV (duty=%u/%u)", curUv, afterUv, curDuty, per);
    return (curDuty == targetDuty) ? kIOReturnSuccess : kIOReturnIOError;
}

void PascalGPU::pmu580VramWriteBytes(uint32_t phys, const void *src, uint32_t len) {
    const uint8_t *p = (const uint8_t *)src;
    for (uint32_t o = 0; o < len; o += 4u) {
        uint32_t w = 0;
        const uint32_t rem = len - o;
        if (rem >= 4u) w = le32(p, o);
        else { for (uint32_t b = 0; b < rem; b++) w |= ((uint32_t)p[o + b]) << (8u * b); }
        pmu580VramWr(phys + o, w);
    }
}

void PascalGPU::pmu580VramReadBytes(uint32_t phys, void *dst, uint32_t len) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t o = 0; o < len; o += 4u) {
        const uint32_t w = pmu580VramRd(phys + o);
        const uint32_t rem = len - o;
        const uint32_t n = rem >= 4u ? 4u : rem;
        for (uint32_t b = 0; b < n; b++) p[o + b] = (uint8_t)(w >> (8u * b));
    }
}

// 0.46.5 (gtx1050): boot diretto del PMU dopo reset HW del falcon (skipSec2=true).
// 1) reset HW stile nvkm_falcon_reset (gp102_flcn_reset_eng: pulse 0x3c0; attesa scrubbing 0x10c&6)
// 2) legge IMEM a vari indirizzi (per capire se il PIO read funziona / cosa c'e')
// 3) carica il bootloader LS in IMEM a blImem (0x5e00) via PIO (0x180 control|BIT24, 0x188 tag, 0x184 data)
// 4) scrive il descrittore bld v2 (84B) in DMEM[0]: ctx_dma=0, argc=1, argv=argsOff
// Kill-switch: -pga_pmuimem0 (salta il write IMEM), -pga_pmudesc0 (salta il desc DMEM)
bool PascalGPU::pmu580LoadBl(uint32_t out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    if (!fWpr) return false;
    const uint8_t *w = (const uint8_t *)fWpr->getBytesNoCopy();
    const uint32_t wn = fWpr->getLength();
    uint32_t lsb = 0;
    for (uint32_t o = 0; o + 24u <= wn && le32(w, o) != 0xffffffffu; o += 24u) {
        if (le32(w, o) == 0u) { lsb = le32(w, o + 4u); break; }
    }
    if (lsb == 0u || lsb + 240u > wn) { setProperty("PS-pmu580-bl-info", "no-pmu-lsb"); return false; }
    const uint32_t imgOff  = le32(w, lsb + 192u + 0u);
    const uint32_t blSize0 = le32(w, lsb + 192u + 12u);
    const uint32_t blImem  = le32(w, lsb + 192u + 16u);
    const uint32_t bldOff  = le32(w, lsb + 192u + 20u);
    const uint32_t blSize  = (blSize0 + 0xffu) & ~0xffu;
    if (blSize == 0u || blSize > 0x2000u || imgOff + blSize > wn || bldOff + 84u > wn) {
        setProperty("PS-pmu580-bl-info", "bad-pmu-lsb");
        return false;
    }
    const uint32_t hwcfg = rd32(kPmuBase + 0x108u);
    const uint32_t codeLimit = (hwcfg & 0x1ffu) << 8;
    const uint32_t dmemLimit = ((hwcfg >> 9) & 0x1ffu) << 8;
    const uint32_t argsOff = dmemLimit - (uint32_t)sizeof(pmu580_args_gp102);
    out[0] = blImem; out[1] = blSize; out[2] = bldOff; out[3] = argsOff;

    char buf[256];
    snprintf(buf, sizeof buf, "hwcfg=%08x ver=%08x codeLim=%x dataLim=%x cpuctl=%08x sctl=%08x tidx=%08x d048=%08x d0dc=%08x d624=%08x",
             hwcfg, rd32(kPmuBase + 0x12cu), codeLimit, dmemLimit, rd32(kPmuBase + 0x100u),
             rd32(kPmuBase + 0x240u), rd32(kPmuBase + 0x148u), rd32(kPmuBase + 0x048u),
             rd32(kPmuBase + 0x0dcu), rd32(kPmuBase + 0x624u));
    setProperty("PS-pmu580-hw", buf);

    // letture PIO IMEM: [0], [5e00], [5e00+4], [1000], [3800], [5f00]
    wr32(kPmuBase + 0x180u, (1u << 25) | 0x0000u);
    const uint32_t s0 = rd32(kPmuBase + 0x184u), s0b = rd32(kPmuBase + 0x184u);
    wr32(kPmuBase + 0x180u, (1u << 25) | blImem);
    const uint32_t s1 = rd32(kPmuBase + 0x184u), s2 = rd32(kPmuBase + 0x184u);
    wr32(kPmuBase + 0x180u, (1u << 25) | 0x1000u);
    const uint32_t s3 = rd32(kPmuBase + 0x184u);
    wr32(kPmuBase + 0x180u, (1u << 25) | (blImem + 0x100u));
    const uint32_t s4 = rd32(kPmuBase + 0x184u);
    wr32(kPmuBase + 0x180u, (1u << 25) | 0x3800u);
    const uint32_t s5 = rd32(kPmuBase + 0x184u);
    snprintf(buf, sizeof buf, "im0=%08x/%08x im5e00=%08x %08x im1000=%08x im5f00=%08x im3800=%08x | exp0=%08x app=%08x exp5f00=%08x",
             s0, s0b, s1, s2, s3, s4, s5, le32(w, imgOff), le32(w, imgOff + 0x100u), le32(w, imgOff + 0x100u));
    setProperty("PS-pmu580-imem-pre", buf);

    // 2) carica il bootloader in IMEM via PIO (0x100 byte = un blocco/tag)
    bool blOk = false;
    if (bootFlag("-pga_pmuimem0")) {
        setProperty("PS-pmu580-imem-post", "disabled");
    } else {
        wr32(kPmuBase + 0x180u, blImem | (1u << 24));
        uint32_t tag = (blImem >> 8) & 0xffu, i = 0;
        for (; i < blSize / 4u; i++) {
            if ((i & 0x3fu) == 0u) wr32(kPmuBase + 0x188u, tag++);
            wr32(kPmuBase + 0x184u, le32(w, imgOff + i * 4u));
        }
        for (; (i & 0x3fu) != 0u; i++) wr32(kPmuBase + 0x184u, 0u);
        wr32(kPmuBase + 0x180u, (1u << 25) | blImem);
        const uint32_t q0 = rd32(kPmuBase + 0x184u), q1 = rd32(kPmuBase + 0x184u),
                       q2 = rd32(kPmuBase + 0x184u), q3 = rd32(kPmuBase + 0x184u);
        blOk = q0 == le32(w, imgOff) && q1 == le32(w, imgOff + 4u) &&
               q2 == le32(w, imgOff + 8u) && q3 == le32(w, imgOff + 12u);
        snprintf(buf, sizeof buf, "post=%08x %08x %08x %08x ok=%d", q0, q1, q2, q3, blOk ? 1 : 0);
        setProperty("PS-pmu580-imem-post", buf);
    }

    // 3) descrittore bld v2 (21 parole = 84 byte) in DMEM[0]; word8=ctx_dma(0), word19=argc(1), word20=argv(argsOff)
    bool dOk = false;
    if (bootFlag("-pga_pmudesc0")) {
        setProperty("PS-pmu580-desc-post", "disabled");
    } else {
        uint32_t dw[21];
        for (uint32_t i = 0; i < 21u; i++) dw[i] = le32(w, bldOff + i * 4u);
        // 0.46.6: ctx_dma = "porta" xfer del falcon PMU (gm200_pmu_flcn_bind_inst: 0xe00=4 -> porta 4 = VRAM fisica).
        // Il bootloader fa xtargets = port | port<<8 | port<<12 (code/data/store); con port=0 (VIRT) la DMA non parte.
        uint32_t dport = 4u;
        { int pv = 0; if (PE_parse_boot_argn("-pga_pmudport", &pv, sizeof pv)) dport = (uint32_t)pv & 7u; }
        dw[8] = dport; dw[19] = 1u; dw[20] = argsOff;
        wr32(kPmuBase + 0x1c0u, (1u << 24) | 0u);
        for (uint32_t i = 0; i < 21u; i++) wr32(kPmuBase + 0x1c4u, dw[i]);
        wr32(kPmuBase + 0x1c0u, (1u << 25) | 0u);
        const uint32_t d0 = rd32(kPmuBase + 0x1c4u), d1 = rd32(kPmuBase + 0x1c4u);
        wr32(kPmuBase + 0x1c0u, (1u << 25) | 32u);
        const uint32_t d8 = rd32(kPmuBase + 0x1c4u);
        wr32(kPmuBase + 0x1c0u, (1u << 25) | 76u);
        const uint32_t d19 = rd32(kPmuBase + 0x1c4u), d20 = rd32(kPmuBase + 0x1c4u);
        dOk = d0 == dw[0] && d8 == dport && d19 == 1u && d20 == argsOff;
        snprintf(buf, sizeof buf, "d0=%08x %08x d8=%08x(port=%u) d19=%08x d20=%08x expargv=%08x ok=%d", d0, d1, d8, dport, d19, d20, argsOff, dOk ? 1 : 0);
        setProperty("PS-pmu580-desc-post", buf);
    }
    return blOk && dOk;
}

// 0.46.7: carica APP (codice+data) direttamente via PIO IMEM/DMEM e avvia a app_imem_entry.
// Bypassa il bootloader e la sua DMA (porta 4 leggeva dati sbagliati: IMEM[0]=475f6e15 invece di 0060c0d0).
bool PascalGPU::pmu580LoadAppPio(const void *descRaw, uint32_t argsOff) {
    const pmu580_ls_desc_v2 *desc = (const pmu580_ls_desc_v2 *)descRaw;
    if (!fWpr || !desc) return false;
    const uint8_t *w = (const uint8_t *)fWpr->getBytesNoCopy();
    const uint32_t wn = fWpr->getLength();
    uint32_t lsb = 0;
    for (uint32_t o = 0; o + 24u <= wn && le32(w, o) != 0xffffffffu; o += 24u) {
        if (le32(w, o) == 0u) { lsb = le32(w, o + 4u); break; }
    }
    if (lsb == 0u || lsb + 240u > wn) return false;
    const uint32_t imgOff  = le32(w, lsb + 192u + 0u);
    const uint32_t appOff  = imgOff + desc->app_start_offset;
    const uint32_t codeOff = appOff + desc->app_resident_code_offset;
    const uint32_t codeSize = desc->app_resident_code_size;
    const uint32_t dataOff = appOff + desc->app_resident_data_offset;
    const uint32_t dataSize = desc->app_resident_data_size;
    if (codeSize == 0u || codeSize > 0x10000u || dataSize > 0x10000u) return false;
    if (codeOff + codeSize > wn || dataOff + dataSize > wn) return false;

    const uint32_t pages = (codeSize + 0xffu) >> 8;
    // 0.46.32: cave iniettata nel padding della pagina di codice 0x38 (0x3890..0x38b7, era a zero).
    // Entra da 0x1c12 (lbra 0x3890, era lbra 0x1bb9) solo sul percorso trap. Se reason==0x10
    // incrementa di 1 il pc salvato nel frame ([saved_sp+0xc]) prima dell'epilogo:
    //   0x61e9 -> 0x61ea (confine d'istruzione successivo) invece di rieseguire la stessa istruzione.
    static const uint8_t kTrap10Cave[40] = {
        0xfe,0xc9,0x01, 0xb6,0x95,0x14, 0x33,0x90,0x10,0x08, 0x3e,0xb9,0x1b,0x00,
        0xd8,0xbc,0x1a,0x00,0x00, 0x98,0x88,0x00, 0x98,0x87,0x00, 0x98,0x79,0x03,
        0x90,0x99,0x01, 0xb5,0x79,0x03, 0x3e,0xb9,0x1b,0x00, 0x00,0x00
    };
    const bool trap10fix = !bootFlag("-pga_notrap10fix");
    // 1) codice -> IMEM fisico 0.., pagina virtuale p (= indirizzo virtuale p*0x100)
    for (uint32_t p = 0; p < pages; p++) {
        wr32(kPmuBase + 0x180u, (1u << 24) | (p << 8));
        wr32(kPmuBase + 0x188u, p);
        for (uint32_t j = 0; j < 64u; j++) {
            const uint32_t o = p * 0x100u + j * 4u;
            uint32_t cw = (o + 4u <= codeSize) ? le32(w, codeOff + o) : 0u;
            // 0.46.12: patch in RAM (non nel file WPR: SEC2 verifica la firma e rifiuta il WPR modificato, mbox0=0x11)
            //  0x1cb4 mov r8, r11 (era mov r0, r11)  -> argv sopravvive all'lcall 0x139d (mpush/mpop r8)
            //  0x1cfa mov r10, r8 (era mov r10, r0)  -> 0x390c riceve argv non-zero
            if (o == 0x1cb4u) cw = (cw & 0xffff0000u) | 0x0000b8b2u;
            if (o == 0x1cf8u) cw = (cw & 0x00ffffffu) | 0x8a000000u;
            // 0.46.20: dispatch 0xa61 davanti a reason 0x10 (tstatus=0x0102d0d0, bit24): trattarlo come trap0
            //  0xa70 cmp b8 $r9 0xff (era 0x3)      -> "bra a" 0xa72 non salta per r9<=0xff
            //  0xa78 bra b8 $r9 0x2 e 0xa9d (era ne) -> r9!=2 cade su 0xa7d -> 0xa8d (lcall 0x29d)
            if (o == 0xa70u) cw = 0x0cf4ff96u;
            if (o == 0xa78u) cw = 0x02903318u;
            // 0.46.33: sul reason 0x10 avanza il pc salvato di +1 (via cave 0x3890) invece del loop infinito
            // (0.46.32 non applicava nulla: 0x1c12 non e' allineato a parola; l'lbra 0x1bb9 sta a cavallo
            //  dei word 0x1c10 e 0x1c14 -> patch su entrambi)
            if (trap10fix) {
                // 0x1c10: 0a 00 3e b9 -> 0a 00 3e 90 ; 0x1c14: 1b 00 b2 a9 -> 38 00 b2 a9
                //   -> 0x1c12: lbra 0x3890 (era lbra 0x1bb9)
                if (o == 0x1c10u) cw = (cw & 0x0000ffffu) | 0x903e0000u;
                if (o == 0x1c14u) cw = (cw & 0xffff0000u) | 0x00000038u;
                // 0.46.34: 0xa7d lbra 0xa8d -> lbra 0xa9f: i reason sconosciuti (0x10) saltano lcall 0x29d
                //   (0xa7c e' a cavallo: byte 0x24 = ultimo byte della bra a 0xa79, poi 3e 8d 0a 00)
                if (o == 0xa7cu) cw = (cw & 0x000000ffu) | 0x0a9f3e00u;
                if (o >= 0x3890u && o < 0x38b8u) cw = le32(kTrap10Cave, o - 0x3890u);
            }
            wr32(kPmuBase + 0x184u, cw);
        }
    }
    // 2) data -> DMEM 0..
    if (dataSize) {
        wr32(kPmuBase + 0x1c0u, (1u << 24) | 0u);
        for (uint32_t i = 0; i < dataSize / 4u; i++) wr32(kPmuBase + 0x1c4u, le32(w, dataOff + i * 4u));
    }
    // 2b) 0.46.16: pre-carica via CODE window le pagine overlay delle classi 1 (virt 0x39..0x5a),
    // 2 (0x5b..0x5c) e 0x1d (0x116..0x11c) con lo stesso mapping phys<->virt del loader interno
    // (bump crescente da 0x39, virt discendente). Poi marca il bitmap D[0x1c44] e porta il bump
    // a 0x6400: il loader xcld dell'app trova VTLB hit usable e salta (dati gia' presenti),
    // e 0x390c trova codice vero invece delle pagine vuote lasciate da xcld.
    if (!bootFlag("-pga_nopreload")) {
        uint32_t vlist[53];
        uint32_t nv = 0;
        for (uint32_t v = 0x5au; v >= 0x39u; v--) vlist[nv++] = v;      // classe 1: 34 pagine
        for (uint32_t v = 0x5cu; v >= 0x5bu; v--) vlist[nv++] = v;      // classe 2: 0x5c,0x5b
        for (uint32_t v = 0x11cu; v >= 0x116u; v--) vlist[nv++] = v;    // classe 0x1d: 7 pagine
        for (uint32_t v = 0x12du; v >= 0x124u; v--) vlist[nv++] = v;    // classe 0x22: 10 pagine (0.46.18)
        for (uint32_t i = 0; i < nv; i++) {
            const uint32_t virt = vlist[i];
            const uint32_t phys = 0x39u + i;
            wr32(kPmuBase + 0x180u, (1u << 24) | (phys << 8));
            wr32(kPmuBase + 0x188u, virt);
            const uint32_t off = 0x1100u + virt * 0x100u;
            for (uint32_t j = 0; j < 64u; j++) wr32(kPmuBase + 0x184u, le32(w, off + j * 4u));
        }
        wr32(kPmuBase + 0x1c0u, (1u << 24) | 0x1224u); wr32(kPmuBase + 0x1c4u, (0x39u + nv) << 8);
        wr32(kPmuBase + 0x1c0u, (1u << 24) | 0x1c44u); wr32(kPmuBase + 0x1c4u, 0x20000006u);
        wr32(kPmuBase + 0x1c0u, (1u << 24) | 0x1c48u); wr32(kPmuBase + 0x1c4u, 0x00000004u);   // 0.46.18: bitmap word1 bit2 = classe 0x22
        wr32(kPmuBase + 0x180u, (1u << 25) | (0x39u << 8));
        const uint32_t pv0 = rd32(kPmuBase + 0x184u);
        wr32(kPmuBase + 0x180u, (1u << 25) | (0x63u << 8));
        const uint32_t pv1 = rd32(kPmuBase + 0x184u);
        char pb2[256];
        wr32(kPmuBase + 0x180u, (1u << 25) | (0x64u << 8));
        const uint32_t pv2 = rd32(kPmuBase + 0x184u);
        wr32(kPmuBase + 0x180u, (1u << 25) | (0x6du << 8));
        const uint32_t pv3 = rd32(kPmuBase + 0x184u);
        snprintf(pb2, sizeof pb2, "nv=%u pre39=%08x exp=%08x pre63=%08x exp=%08x pre64=%08x exp=%08x pre6d=%08x exp=%08x", nv,
                 pv0, le32(w, 0x1100u + 0x5a00u), pv1, le32(w, 0x1100u + 0x11600u),
                 pv2, le32(w, 0x1100u + 0x12d00u), pv3, le32(w, 0x1100u + 0x12400u));
        setProperty("PS-pmu580-preload", pb2);
    }
    // 0.46.28: FIX sorgente del preload runtime. Le pagine 0x2bf..0x310 vanno prese
    // dall'array overlay del PMU (file 0x1100 + addr, cioe' 0x1100 + page*0x100), che
    // copre in modo LINEARE 0x3900..0x31191 (99 segmenti contigui di desc.bin).
    // La "data mirror" usata in 0.46.26/0.46.27 (0x32300 + page*0x100) NON e' del PMU:
    // l'immagine PMU finisce a 0x4a500 (img 0x1000 + ucode 0x31300 + data 0x18200) e
    // 0x32300 + 0x2bf00 = 0x5e200 cade dentro l'immagine SEC2 (0x56000..0x8c100)!
    // Il "codice runtime" letto a 0x2d0xx chiamava 0x49e6/0x8cd0/... che nel layout PMU
    // sono a meta' istruzione (0x49e6 = dentro il claim-id della funzione 0x49ac, chiamata
    // da 0x3b35) -> claim duplicato 0x4c -> exit. Erano byte SEC2, non classi runtime.
    // Stesso layout phys 0x82..0xd3 + bitmap word3 0x3fff (classi 0x60..0x6d caricate)
    // ma con i byte VERI dell'overlay PMU (0x2ca..0x310 = codice reale, es. 0x2db91 SHA1).
    if (!bootFlag("-pga_nopreloadrt")) {
        uint32_t rvlist[82];
        uint32_t rnv = 0;
        for (uint32_t v = 0x310u; v >= 0x2bfu; v--) rvlist[rnv++] = v;   // 0x2bf..0x310 = 82 pagine
        const uint32_t rtPhys = 0x82u;
        for (uint32_t i = 0; i < rnv; i++) {
            const uint32_t virt = rvlist[i];
            const uint32_t phys = rtPhys + i;
            wr32(kPmuBase + 0x180u, (1u << 24) | (phys << 8));
            wr32(kPmuBase + 0x188u, virt);
            const uint32_t off = 0x1100u + virt * 0x100u;
            for (uint32_t j = 0; j < 64u; j++) wr32(kPmuBase + 0x184u, le32(w, off + j * 4u));
        }
        // bitmap word3 (D[0x1c50]) classi 0x60..0x6d (96..109): bit 0..13
        wr32(kPmuBase + 0x1c0u, (1u << 24) | 0x1c50u); wr32(kPmuBase + 0x1c4u, 0x00003fffu);
        wr32(kPmuBase + 0x180u, (1u << 25) | (0x82u << 8));
        const uint32_t rt310 = rd32(kPmuBase + 0x184u);   // phys 0x82 = virt 0x310
        wr32(kPmuBase + 0x180u, (1u << 25) | (0xc2u << 8));
        const uint32_t rt2d0 = rd32(kPmuBase + 0x184u);   // phys 0xc2 = virt 0x2d0 (trap page 0.46.26)
        wr32(kPmuBase + 0x180u, (1u << 25) | (0xd3u << 8));
        const uint32_t rt2bf = rd32(kPmuBase + 0x184u);   // phys 0xd3 = virt 0x2bf
        char rtb[200];
        snprintf(rtb, sizeof rtb, "rnv=%u 310=%08x exp=%08x 2d0=%08x exp=%08x 2bf=%08x exp=%08x",
                 rnv, rt310, le32(w, 0x1100u + 0x31000u), rt2d0, le32(w, 0x1100u + 0x2d000u),
                 rt2bf, le32(w, 0x1100u + 0x2bf00u));
        setProperty("PS-pmu580-preload-rt", rtb);
    }
    // 0.46.30: l'app arriva a 0x6300 (classe 5 = pagine 0x62..0x64) con VM_NO_HIT:
    // la lista classi del contesto D[0x1c34]+0x20 = {3,4} carica solo le classi 3/4.
    // Pre-carica in VTLB le pagine 0x63/0x64 della classe 5 (phys 0xd4/0xd5) cosi'
    // il salto a 0x6300 trova la pagina mappata e vediamo dove prosegue.
    if (!bootFlag("-pga_nopreloadc5")) {
        const uint32_t c5v[2] = { 0x64u, 0x63u };
        for (uint32_t i = 0; i < 2u; i++) {
            const uint32_t virt = c5v[i];
            const uint32_t phys = 0xd4u + i;
            wr32(kPmuBase + 0x180u, (1u << 24) | (phys << 8));
            wr32(kPmuBase + 0x188u, virt);
            const uint32_t off = 0x1100u + virt * 0x100u;
            for (uint32_t j = 0; j < 64u; j++) wr32(kPmuBase + 0x184u, le32(w, off + j * 4u));
        }
        wr32(kPmuBase + 0x180u, (1u << 25) | (0xd4u << 8));   // phys 0xd4 = virt 0x64
        const uint32_t c5a = rd32(kPmuBase + 0x184u);
        wr32(kPmuBase + 0x180u, (1u << 25) | (0xd5u << 8));   // phys 0xd5 = virt 0x63
        const uint32_t c5b = rd32(kPmuBase + 0x184u);
        char c5b2[220];
        snprintf(c5b2, sizeof c5b2, "p64=%08x exp=%08x p63=%08x exp=%08x", c5a, le32(w, 0x1100u + 0x6400u), c5b, le32(w, 0x1100u + 0x6300u));
        setProperty("PS-pmu580-preload-c5", c5b2);
    }
    // 3) rilettura di verifica
    wr32(kPmuBase + 0x180u, (1u << 25) | 0u);
    const uint32_t v0 = rd32(kPmuBase + 0x184u), v1 = rd32(kPmuBase + 0x184u);
    wr32(kPmuBase + 0x180u, (1u << 25) | ((pages - 1u) << 8));
    const uint32_t vl = rd32(kPmuBase + 0x184u);
    wr32(kPmuBase + 0x1c0u, (1u << 25) | 0u);
    const uint32_t d0 = rd32(kPmuBase + 0x1c4u), d1 = rd32(kPmuBase + 0x1c4u);
    const bool ok = v0 == le32(w, codeOff) && v1 == le32(w, codeOff + 4u) &&
                    d0 == le32(w, dataOff) && d1 == le32(w, dataOff + 4u);
    // 0.46.11: stub a IMEM 0x4000 (pag virt 0x40): $xcbase=0x7fe011 (blob ombra 0x7fe00000 >>8),
    // $xtargets=0x4404 (porta 4), sp=0x60c0, r10=argc=1, r11=argv=argsOff (come fa il bootloader WPR:
    // r10=D[0x4c]=argc, r11=D[0x50]=argv -> il main dell'app (0x1cac: r0=r11) passa argv a 0x390c,
    // se argv==0 salta il loader dei overlay {1,2,0x1d} e finisce su VM_NO_HIT a 0xe79f).
    uint32_t stub[64] = {
        0x00e0118fu, 0xfe7ff3f0u, 0x048900f6u, 0x9bb20044u, 0xd000bbfeu, 0x000060c0u, 0x0a0004feu, 0xffd08b01u,
        0x00007e00u, 0x0002f800u, 0u, 0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
    };
    // word7 = 01 8b d0 ff: (mov r10 1) ultimo byte + (mov r11 imm16=argsOff) 8b lo hi -> imm a bit16..31
    stub[7] = 0x8b01u | ((argsOff & 0xffffu) << 16);
    // 0.46.19: phys 0x64 collideva con la pagina 0x12d pre-caricata (virt 0x12d -> phys 0x64,
    // vtlb-hi2 0.46.18: v311=01000064, poi 0x12d ricaricata a 0x6e). Spostato a phys 0x81
    // (dopo le classi caricate il bump arriva a 0x80, quindi 0x81..0xff sono libere).
    const uint32_t stubAddr = 0x8100u;
    const uint32_t stubVirt = 0x311u;
    wr32(kPmuBase + 0x180u, (1u << 24) | stubAddr);
    wr32(kPmuBase + 0x188u, stubVirt);
    for (uint32_t i = 0; i < 64u; i++) wr32(kPmuBase + 0x184u, stub[i]);
    wr32(kPmuBase + 0x180u, (1u << 25) | stubAddr);
    const uint32_t u0 = rd32(kPmuBase + 0x184u), u1 = rd32(kPmuBase + 0x184u);
    const bool stubOk = u0 == stub[0] && u1 == stub[1];
    char b[320];
    snprintf(b, sizeof b, "img=%x app=%x code=%x+%x(%u pg) data=%x+%x | im0=%08x %08x exp=%08x %08x | dm0=%08x %08x exp=%08x %08x | last=%08x | argv=%04x stub=%08x %08x ok=%d | ok=%d",
             imgOff, appOff, codeOff, codeSize, pages, dataOff, dataSize,
             v0, v1, le32(w, codeOff), le32(w, codeOff + 4u),
             d0, d1, le32(w, dataOff), le32(w, dataOff + 4u), vl, argsOff, u0, u1, stubOk ? 1 : 0, ok ? 1 : 0);
    setProperty("PS-pmu580-apppio", b);
    return ok && stubOk;
}

bool PascalGPU::pmu580BuildVmm() {
    const uint32_t savedWin = rd32(NV_PBUS_BAR0_WINDOW);
    fPraminWin = 0xffffffffu;
    // Zero 28 KiB page tables + instance block
    for (uint32_t a = kPmu580InstBase; a < kPmu580InstBase + 0x7000u; a += 4u) pmu580VramWr(a, 0);
    // Zero 2.5 MiB super-surface
    for (uint32_t a = kPmu580SsBase; a < kPmu580SsBase + PMU580_SS_SIZE; a += 4u) pmu580VramWr(a, 0);

    // Build GP107 VER2 4 KiB VMM mapping kPmu580SsVa (0x04000000, 0x280000 B) -> kPmu580SsBase
    pmu580VramWr(kPmu580Pd3, gp100Pde(kPmu580Pd2));
    pmu580VramWr(kPmu580Pd2, gp100Pde(kPmu580Pd1));
    pmu580VramWr(kPmu580Pd1, gp100Pde(kPmu580Pd0));
    // PD0 index 0x20 (0x04000000) -> Pt0 (512 pages), PD0 index 0x21 (0x04200000) -> Pt1 (128 pages)
    pmu580VramWr(kPmu580Pd0 + 0x20u * 16u + 8u, gp100Pde(kPmu580Pt0));
    pmu580VramWr(kPmu580Pd0 + 0x21u * 16u + 8u, gp100Pde(kPmu580Pt1));
    for (uint32_t i = 0; i < 512u; i++) {
        uint64_t pte = ((uint64_t)(kPmu580SsBase + i * 0x1000u) >> 4) | 1ull;
        pmu580VramWr(kPmu580Pt0 + i * 8u, (uint32_t)pte);
        pmu580VramWr(kPmu580Pt0 + i * 8u + 4u, (uint32_t)(pte >> 32));
    }
    for (uint32_t i = 0; i < 128u; i++) {
        uint64_t pte = ((uint64_t)(kPmu580SsBase + (512u + i) * 0x1000u) >> 4) | 1ull;
        pmu580VramWr(kPmu580Pt1 + i * 8u, (uint32_t)pte);
        pmu580VramWr(kPmu580Pt1 + i * 8u + 4u, (uint32_t)(pte >> 32));
    }
    // Instance block PDB pointer (VER2 | 64 KiB PDE)
    pmu580VramWr(kPmu580Inst + 0x200u, kPmu580Pd3 | (1u << 10) | (1u << 11));
    pmu580VramWr(kPmu580Inst + 0x208u, 0xffffffffu);
    pmu580VramWr(kPmu580Inst + 0x20cu, 0x0001ffffu);

    // Super-surface header: write 64-bit ss_va at SS_OFF_HDR (0x10600)
    pmu580VramWr(kPmu580SsBase + PMU580_SS_OFF_HDR, (uint32_t)kPmu580SsVa);
    pmu580VramWr(kPmu580SsBase + PMU580_SS_OFF_HDR + 4u, (uint32_t)(kPmu580SsVa >> 32));
    OSSynchronizeIO();

    const bool ok = pmu580VramRd(kPmu580Inst + 0x200u) == (kPmu580Pd3 | (1u << 10) | (1u << 11)) &&
                    pmu580VramRd(kPmu580SsBase + PMU580_SS_OFF_HDR) == (uint32_t)kPmu580SsVa;
    wr32(NV_PBUS_BAR0_WINDOW, savedWin);
    (void)rd32(NV_PBUS_BAR0_WINDOW);
    fPraminWin = 0xffffffffu;

    // Flush FB/BAR writes (nvkm_bar_flush) before MMU TLB invalidation
    wr32(0x00070000u, 1u);
    (void)waitReg(0x00070000u, 1u, false, 2000);

    // Invalidate MMU TLB for new PMU PDB
    waitReg(NV_MMU_CTRL, 0x00ff0000u, true, 2000);
    wr32(NV_MMU_INV_PDB, (kPmu580Pd3 >> 12) << 4);
    wr32(NV_MMU_INV_PDB_HI, 0);
    wr32(NV_MMU_INV_TRIGGER, 0x80000001u);
    return ok && waitReg(NV_MMU_CTRL, 0x00008000u, true, 2000);
}

bool PascalGPU::pmu580BindInst() {
    // gp102_pmu_bind_inst + gm200_flcn_bind_inst (BAR0 + 0x10a000)
    const uint32_t instblk = (1u << 30) | (0u << 28) | (kPmu580Inst >> 12);
    mask32(kPmuBase + 0x048u, 0x1u, 0x1u);
    mask32(kPmuBase + PMU580_FLCN_REG_FBIF_CTL, 1u << 16, 1u << 16);
    wr32(kPmuBase + PMU580_FLCN_REG_INSTBLK, instblk);
    // Wait for CTXSW pending ((0x0dc & 0x7000) >> 12 == 5)
    bool ctxOk = false;
    uint32_t ctxMid = 0, ctxAfter = 0;
    for (uint32_t t = 0; t < 1000u; t++) {
        ctxMid = rd32(kPmuBase + PMU580_FLCN_REG_CTXSW);
        if (((ctxMid >> 12) & 0x7u) == 5u) { ctxOk = true; break; }
        IODelay(10);
    }
    wr32(kPmuBase + PMU580_FLCN_REG_CTXACK, 2u);
    for (uint32_t t = 0; t < 1000u; t++) {
        ctxAfter = rd32(kPmuBase + PMU580_FLCN_REG_CTXSW);
        if (((ctxAfter >> 12) & 0x7u) == 0u) break;
        IODelay(10);
    }
    wr32(kPmuBase + PMU580_FLCN_REG_IRQACK, 8u);

    // gm200_pmu_flcn_bind_inst: PMU FBIF base is 0xe00 (NOT 0x600)!
    // DMAIDX 0 = UCODE (VRAM phys = 0x4), DMAIDX 1 = VIRT (0x0), DMAIDX 2 = PHYS_VID (0x4),
    // DMAIDX 3 = PHYS_SYS_COH (0x5), DMAIDX 4 = PHYS_SYS_NCOH (0x6)
    mask32(kPmuBase + 0xe00u, 0x7u, 0x4u);
    mask32(kPmuBase + 0xe04u, 0x7u, 0x0u);
    mask32(kPmuBase + 0xe08u, 0x7u, 0x4u);
    mask32(kPmuBase + 0xe0cu, 0x7u, 0x5u);
    mask32(kPmuBase + 0xe10u, 0x7u, 0x6u);
    wr32(kPmuBase + PMU580_FLCN_REG_FBIF_INST, instblk);
    mask32(kPmuBase + PMU580_FLCN_REG_FBIF_CTL, 1u << 16, 1u << 16);
    mask32(kPmuBase + 0x0a4u, 1u << 3, 1u << 3);
    wr32(kPmuBase + PMU580_FLCN_REG_IRQACK, 8u);

    char bbuf[192];
    snprintf(bbuf, sizeof bbuf, "ok=%d mid=%08x after=%08x fin=%08x cur=%08x nxt=%08x tc0=%08x tc1=%08x fctl=%08x",
             ctxOk ? 1 : 0, ctxMid, ctxAfter,
             rd32(kPmuBase + PMU580_FLCN_REG_CTXSW),
             rd32(kPmuBase + 0x050u), rd32(kPmuBase + 0x054u),
             rd32(kPmuBase + 0xe00u), rd32(kPmuBase + 0xe04u), rd32(kPmuBase + 0xe24u));
    setProperty("PS-pmu580-bind-diag", bbuf);
    return ctxOk;
}

IOReturn PascalGPU::pmu580RestorePreOs() {
    fPmu580Ready = false;
    setProperty("PS-pmu580-ready", "No");
    if (!fMmio || !fRom) return kIOReturnNotReady;
    // Fail-closed: halt/reset PMU falcon and re-run VBIOS PRE_OS
    wr32(kPmuBase + 0x014u, 0xffffffffu);
    wr32(kPmuBase + PMU580_FLCN_REG_IRQACK, 0xffffffffu);
    runPreOs();
    setProperty("PS-pmu580-state", "restored-preos");
    PSLOG("PMU580: fail-closed restored VBIOS PRE_OS");
    return kIOReturnSuccess;
}

IOReturn PascalGPU::pmu580Boot(uint64_t out[4], bool skipSec2) {
    if (!fMmio) return kIOReturnNotReady;
    int dSlot = fwSlot("nvidia/gp102/pmu/desc.bin");
    if (dSlot < 0 || !fFw[dSlot] || fFw[dSlot]->getLength() < PMU580_DESC_V2_MIN_SIZE) {
        setProperty("PS-pmu580-state", "missing-pmu-desc");
        return kIOReturnNotReady;
    }
    const auto *desc = (const pmu580_ls_desc_v2 *)fFw[dSlot]->getBytesNoCopy();
    if (desc->app_version != PMU580_APP_VERSION_GP10X_580) {
        setProperty("PS-pmu580-state", "bad-app-version");
        return kIOReturnBadArgument;
    }
    if (!pmu580BuildVmm()) {
        setProperty("PS-pmu580-state", "vmm-build-failed");
        return kIOReturnIOError;
    }
    if (!skipSec2) {
        if (const char *se = sec2Bootstrap(0, "boot", "pmu580")) {
            setProperty("PS-pmu580-sec2-err", se);
            setProperty("PS-pmu580-state", "sec2-bootstrap-failed");
            out[0] = 0; out[1] = 3;
            return kIOReturnIOError;
        }
    }
    // 0.46.38/0.46.41: upstream PMU-RTOS WPR mode (default on MX350 1c94 and on 1c91 with bit 0x200 set).
    // Only run the experimental 1c91 falcon reset + PIO reload when on 1c91 without bit 0x200.
    const bool pmuOrig = !fGtx1050 || (fAcrCfg & 0x200u) != 0;
    put32("PS-pmu580-orig", pmuOrig ? 1u : 0u);
    if (skipSec2 && !pmuOrig) {
        // 0.46.5: reset HW del falcon PMU (nvkm_falcon_reset: disable -> enable, gp102_flcn_reset_eng).
        // Il bootstrap dell'ACR (PMU lazy=0 nella WPR modificata) ha gia' avviato l'app senza args:
        // il falcon e' halted e IMEM/DMEM vanno ricaricati da zero.
        mask32(kPmuBase + 0x048u, 0x3u, 0x0u);
        wr32(kPmuBase + 0x014u, 0xffffffffu);
        mask32(kPmuBase + 0x3c0u, 0x1u, 0x1u); IODelay(10); mask32(kPmuBase + 0x3c0u, 0x1u, 0x0u);
        for (uint32_t t = 0; t < 300u && (rd32(kPmuBase + 0x10cu) & 0x6u); t++) IODelay(10);
        mask32(kPmuBase + 0x3c0u, 0x1u, 0x1u); IODelay(10); mask32(kPmuBase + 0x3c0u, 0x1u, 0x0u);
        for (uint32_t t = 0; t < 300u && (rd32(kPmuBase + 0x10cu) & 0x6u); t++) IODelay(10);
        wr32(kPmuBase + 0x084u, rd32(0x00000000u));
        mask32(kPmuBase + 0x624u, 0x80u, 0x80u);
        wr32(kPmuBase + 0x10cu, 0u);
        char rb[200];
        snprintf(rb, sizeof rb, "cpuctl=%08x dmactl=%08x d048=%08x d3c0=%08x d624=%08x d10c=%08x d084=%08x",
                 rd32(kPmuBase + 0x100u), rd32(kPmuBase + 0x10cu), rd32(kPmuBase + 0x048u),
                 rd32(kPmuBase + 0x3c0u), rd32(kPmuBase + 0x624u), rd32(kPmuBase + 0x10cu), rd32(kPmuBase + 0x084u));
        setProperty("PS-pmu580-reset", rb);
    }
    // Configure PMU IRQs first (matching gp102_pmu_init)
    wr32(kPmuBase + 0x014u, 0xffffffffu);
    wr32(kPmuBase + PMU580_FLCN_REG_IRQACK, 0xffffffffu);
    wr32(kPmuBase + 0x040u, 0);
    wr32(kPmuBase + 0x044u, 0);
    wr32(kPmuBase + 0x01cu, 0xff81ff52u);
    wr32(kPmuBase + 0x010u, 0x000000f3u);

    (void)pmu580BindInst();

    // 0.46.11: DMEM size/argsOff PRIMA del load PIO (lo stub passa argv=argsOff al main dell'app)
    const uint32_t hwcfg = rd32(kPmuBase + 0x108u);
    const uint32_t dmemLimit = ((hwcfg >> 9) & 0x1ffu) << 8;
    if (dmemLimit < sizeof(pmu580_args_gp102) + 256u) {
        setProperty("PS-pmu580-state", "bad-dmem-limit");
        return kIOReturnIOError;
    }
    const uint32_t argsOff = dmemLimit - (uint32_t)sizeof(pmu580_args_gp102);

    const bool pioApp = skipSec2 && !pmuOrig && !bootFlag("-pga_pmuappdma");
    if (skipSec2 && !pmuOrig) {
        if (pioApp) {
            const bool appOk = pmu580LoadAppPio(desc, argsOff);
            setProperty("PS-pmu580-apppio-state", appOk ? "loaded" : "failed");
        } else {
            uint32_t bl[4] = {};
            const bool blOk = pmu580LoadBl(bl);
            setProperty("PS-pmu580-bl", blOk ? "loaded" : "failed");
            char bb[128];
            snprintf(bb, sizeof bb, "imem=%05x size=%x bld=%x argsoff=%x ok=%d", bl[0], bl[1], bl[2], bl[3], blOk ? 1 : 0);
            setProperty("PS-pmu580-bl-params", bb);
        }
    }

    // Write nv_pmu_args_gp102 at limit - 48 (hwcfg/dmemLimit/argsOff calcolati sopra)
    pmu580_args_gp102 args;
    pmu580_args_init(&args, kPmu580SsVa, PMU580_SS_SIZE, PMU580_DEFAULT_CPU_FREQ_HZ);
    const uint32_t dispFuse = rd32(0x00021c04u); // NV_FUSE_STATUS_OPT_DISPLAY (bit 0 = display_disabled)
    args.flags = (dispFuse & 1u) ? 0u : PMU580_ARGS_FLAGS_FBQ;
    put32("PS-pmu580-disp-fuse", dispFuse);
    wr32(kPmuBase + 0x1c0u, (1u << 24) | (argsOff & 0xffffu));
    const uint32_t *aw = (const uint32_t *)&args;
    for (uint32_t i = 0; i < sizeof(args) / 4u; i++) wr32(kPmuBase + 0x1c4u, aw[i]);
    {
        wr32(kPmuBase + 0x1c0u, (1u << 25) | (argsOff & 0xffffu));
        const uint32_t a0 = rd32(kPmuBase + 0x1c4u), a1 = rd32(kPmuBase + 0x1c4u);
        char ab[128];
        snprintf(ab, sizeof ab, "args=%08x %08x exp=%08x %08x", a0, a1, aw[0], aw[1]);
        setProperty("PS-pmu580-args-post", ab);
    }

    // Boot PMU LS RTOS (LS falcon requires CPUCTL_ALIAS 0x130 when CPUCTL bit 6 is set)
    const bool useStub = pioApp && !bootFlag("-pga_pmunostub");
    wr32(kPmuBase + 0x104u, useStub ? 0x31100u : (pioApp ? desc->app_imem_entry : desc->bootloader_entry_point));
    const uint32_t pmuCpu = rd32(kPmuBase + PMU580_FLCN_REG_CPUCTL);
    put32("PS-pmu580-pre-cpuctl", pmuCpu);
    // 0.46.22: test - spegne periodic timer e interrupt enable prima dello start
    // 0.46.31: RIACCESO di default (interrupt come da reset/app); con -pga_nointr si spengono come in 0.46.22-30
    put32("PS-pmu580-intr-pre-en", rd32(kPmuBase + 0x18u));
    if (bootFlag("-pga_nointr")) {
        wr32(kPmuBase + 0x14u, 0xffffffffu);   // INTR_EN_CLR
        wr32(kPmuBase + 0x28u, 0u);            // PERIODIC_ENABLE
        put32("PS-pmu580-intr-pre-en2", rd32(kPmuBase + 0x18u));
    }
    wr32(kPmuBase + ((pmuCpu & 0x40u) ? 0x130u : PMU580_FLCN_REG_CPUCTL), 0x2u);
    put32("PS-pmu580-cpuctl-poststart", rd32(kPmuBase + PMU580_FLCN_REG_CPUCTL));
    wr32(kPmuBase + 0x080u, PMU580_APP_VERSION_GP10X_580);
    IODelay(200);

    bool gotInit = false, haltedSeen = false;
    uint32_t msgHead = 0, irqStat = 0, haltAt = 0;
    // 0.46.23: campiona $tstatus (0xd0) durante l'attesa per vedere la dinamica dei trap
    uint32_t tsLast = rd32(kPmuBase + 0x0d0u), tsChg = 0, tsSeen[12] = {0};
    // 0.46.24: campiona anche BHT[0] (ultimo branch target) per vedere se la uc avanza dopo il trap
    uint32_t bpLast = 0xffffffffu, bpChg = 0, bpSeen[12] = {0};
    // 0.46.25: test - tieni spenti gli interrupt (INTR_EN_CLR + PERIODIC_ENABLE=0) per tutto il polling
    const bool killIntrLoop = bootFlag("-pga_nointrloop");   // 0.46.31: default non si spengono piu' (era !bootFlag)
    for (uint32_t t = 0; t < 30000u; t++) {
        if (killIntrLoop) {
            wr32(kPmuBase + 0x14u, 0xffffffffu);   // INTR_EN_CLR
            wr32(kPmuBase + 0x28u, 0u);            // PERIODIC_ENABLE
        }
        msgHead = rd32(kPmuBase + PMU580_FLCN_REG_MSGQ_HEAD);
        irqStat = rd32(kPmuBase + PMU580_FLCN_REG_IRQSTAT);
        {
            const uint32_t tsNow = rd32(kPmuBase + 0x0d0u);
            if (tsNow != tsLast) {
                tsLast = tsNow;
                if (tsChg < 12u) tsSeen[tsChg] = tsNow;
                if (tsChg < 0xffffffffu) tsChg++;
            }
        }
        {
            wr32(kPmuBase + 0x148u, 0u);
            const uint32_t bpNow = rd32(kPmuBase + 0x14cu);
            if (bpNow != bpLast) {
                bpLast = bpNow;
                if (bpChg < 12u) bpSeen[bpChg] = bpNow;
                if (bpChg < 0xffffffffu) bpChg++;
            }
        }
        if (msgHead != 0u || (irqStat & PMU580_FLCN_REG_IRQSTAT_0x40)) { gotInit = true; break; }
        if (!haltedSeen && (rd32(kPmuBase + PMU580_FLCN_REG_CPUCTL) & PMU580_FLCN_REG_CPUCTL_HALT)) {
            haltedSeen = true; haltAt = t;
        }
        if (haltedSeen && t > haltAt + 3000u) break;   // ~300 ms dopo l'halt: stop
        IODelay(100);
    }
    const bool halted = haltedSeen && !gotInit;
    put32("PS-pmu580-cpuctl-end", rd32(kPmuBase + PMU580_FLCN_REG_CPUCTL));
    {
        char tsb[192];
        int tsp = snprintf(tsb, sizeof tsb, "n=%u:", tsChg);
        const uint32_t lim = tsChg < 12u ? tsChg : 12u;
        for (uint32_t i = 0; i < lim; i++) tsp += snprintf(tsb + tsp, sizeof tsb - (size_t)tsp, " %08x", tsSeen[i]);
        setProperty("PS-pmu580-tslog", tsb);
    }
    {
        char pb[192];
        int pp = snprintf(pb, sizeof pb, "n=%u:", bpChg);
        const uint32_t plim = bpChg < 12u ? bpChg : 12u;
        for (uint32_t i = 0; i < plim; i++) pp += snprintf(pb + pp, sizeof pb - (size_t)pp, " %05x", bpSeen[i]);
        setProperty("PS-pmu580-pclog", pb);
    }
    if (!gotInit || halted) {
        put32("PS-pmu580-halt-mbox0", rd32(kPmuBase + 0x040u));
        put32("PS-pmu580-halt-mbox1", rd32(kPmuBase + 0x044u));
        put32("PS-pmu580-halt-cpuctl", rd32(kPmuBase + PMU580_FLCN_REG_CPUCTL));
        put32("PS-pmu580-halt-sctl", rd32(kPmuBase + 0x240u));
        {
            // 0.46.9: EXCI split, TLB probes, IMEM/DMEM readback per confrontare con l'atteso
            const uint32_t exci = rd32(kPmuBase + 0x0d0u);
            char eb[128];
            snprintf(eb, sizeof eb, "expc=%05x cause=%02x raw=%08x", exci & 0xfffffu, (exci >> 20) & 0x1fu, exci);
            setProperty("PS-pmu580-exci-split", eb);
            char tb[192];
            uint32_t vt[3];
            for (uint32_t i = 0; i < 3u; i++) {
                wr32(kPmuBase + 0x140u, (3u << 24) | (0x3900u + i * 0x100u));
                vt[i] = rd32(kPmuBase + 0x144u);
            }
            snprintf(tb, sizeof tb, "p39=%08x p3a=%08x p44=%08x", vt[0], vt[1], vt[2]);
            setProperty("PS-pmu580-vtlb", tb);
            char ib[192];
            wr32(kPmuBase + 0x180u, (1u << 25) | (0x44u << 8));
            uint32_t iw[4];
            for (uint32_t i = 0; i < 4u; i++) iw[i] = rd32(kPmuBase + 0x184u);
            snprintf(ib, sizeof ib, "%08x %08x %08x %08x exp=%08x", iw[0], iw[1], iw[2], iw[3], 0x1e02708fu);
            setProperty("PS-pmu580-imem-p44", ib);
            const uint32_t daddrs[6] = { 0x1178u, 0x1c80u, 0x1ca8u, 0x1c44u, 0x1224u, 0x1bfcu };
            uint32_t dv[6];
            for (uint32_t i = 0; i < 6u; i++) {
                wr32(kPmuBase + 0x1c0u, (1u << 25) | (daddrs[i] & 0xffffu));
                dv[i] = rd32(kPmuBase + 0x1c4u);
            }
            char db3[224];
            snprintf(db3, sizeof db3, "d1178=%08x d1c80=%08x d1ca8=%08x d1c44=%08x d1224=%08x d1bfc=%08x exp1178=%08x",
                     dv[0], dv[1], dv[2], dv[3], dv[4], dv[5], 0x2944u);
            setProperty("PS-pmu580-dmem-diag", db3);
            {
                // 0.46.13: verifica che la patch RAM (0x1cb4 -> mov r8,r11 ; 0x1cfa -> mov r10,r8) sia in IMEM
                wr32(kPmuBase + 0x180u, (1u << 25) | 0x1cacu);
                const uint32_t pw0 = rd32(kPmuBase + 0x184u);
                wr32(kPmuBase + 0x180u, (1u << 25) | 0x1cb4u);
                const uint32_t pw1 = rd32(kPmuBase + 0x184u);
                wr32(kPmuBase + 0x180u, (1u << 25) | 0x1cf8u);
                const uint32_t pw2 = rd32(kPmuBase + 0x184u);
                wr32(kPmuBase + 0x180u, (1u << 25) | 0x0a70u);
                const uint32_t pw3 = rd32(kPmuBase + 0x184u);
                wr32(kPmuBase + 0x180u, (1u << 25) | 0x0a78u);
                const uint32_t pw4 = rd32(kPmuBase + 0x184u);
                wr32(kPmuBase + 0x180u, (1u << 25) | 0xa7cu);
                const uint32_t pw8 = rd32(kPmuBase + 0x184u);
                wr32(kPmuBase + 0x180u, (1u << 25) | 0x1c10u);
                const uint32_t pw5 = rd32(kPmuBase + 0x184u);
                wr32(kPmuBase + 0x180u, (1u << 25) | 0x1c14u);
                const uint32_t pw7 = rd32(kPmuBase + 0x184u);
                wr32(kPmuBase + 0x180u, (1u << 25) | 0x3890u);
                const uint32_t pw6 = rd32(kPmuBase + 0x184u);
                char pb[320];
                snprintf(pb, sizeof pb, "w1cac=%08x w1cb4=%08x(att 99cfb8b2) w1cf8=%08x(att 8ab202f8) w0a70=%08x(att 0cf4ff96) w0a78=%08x(att 02903318) w0a7c=%08x(att 0a9f3e24) w1c10=%08x(att 903e000a) w1c14=%08x(att a9b20038) w3890=%08x(att b601c9fe)",
                         pw0, pw1, pw2, pw3, pw4, pw8, pw5, pw7, pw6);
                setProperty("PS-pmu580-imem-patch", pb);
            }
            {
                // 0.46.13: stato loader/classi + stack (sp=0x60c0)
                const uint32_t ea2[8] = { 0x1c38u, 0x1c34u, 0x1c04u, 0x1b88u, 0x1bc0u, 0x1220u, 0x1c3cu, 0x1c40u };
                uint32_t ev2[8];
                for (uint32_t i = 0; i < 8u; i++) {
                    wr32(kPmuBase + 0x1c0u, (1u << 25) | (ea2[i] & 0xffffu));
                    ev2[i] = rd32(kPmuBase + 0x1c4u);
                }
                char db4[256];
                snprintf(db4, sizeof db4, "d1c38=%08x d1c34=%08x d1c04=%08x d1b88=%08x d1bc0=%08x d1220=%08x d1c3c=%08x d1c40=%08x",
                         ev2[0], ev2[1], ev2[2], ev2[3], ev2[4], ev2[5], ev2[6], ev2[7]);
                setProperty("PS-pmu580-dmem-diag2", db4);
                {
                    // 0.46.19: contesto (D[0x1abc] = puntatore al salvataggio sp del trap) e struttura D[0x1cb0]
                    const uint32_t ca[16] = {
                        0x1abcu, 0x1ad0u, 0x1ad4u, 0x1ad8u, 0x1adcu, 0x1ae0u, 0x1ae4u, 0x1ae8u,
                        0x1cb0u, 0x1cb4u, 0x1cb8u, 0x1cbcu, 0x1cc0u, 0x1cc4u, 0x1cc8u, 0x1cccu };
                    uint32_t cv[16];
                    for (uint32_t i = 0; i < 16u; i++) {
                        wr32(kPmuBase + 0x1c0u, (1u << 25) | (ca[i] & 0xffffu));
                        cv[i] = rd32(kPmuBase + 0x1c4u);
                    }
                    char cb[256];
                    uint32_t cpos = (uint32_t)snprintf(cb, sizeof cb,
                        "1abc=%08x 1ad0=%08x 1ad4=%08x 1ad8=%08x 1adc=%08x 1ae0=%08x 1ae4=%08x 1ae8=%08x |",
                        cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7]);
                    for (uint32_t i = 8u; i < 16u; i++)
                        cpos += (uint32_t)snprintf(cb + cpos, sizeof cb - cpos, " %08x", cv[i]);
                    setProperty("PS-pmu580-ctx", cb);
                }
                {
                    // 0.46.20: il puntatore in D[0x1abc] valeva 0x35f8 (0.46.19): 16 parole da li'
                    uint32_t xv[16];
                    for (uint32_t i = 0; i < 16u; i++) {
                        wr32(kPmuBase + 0x1c0u, (1u << 25) | ((0x35f8u + i * 4u) & 0xffffu));
                        xv[i] = rd32(kPmuBase + 0x1c4u);
                    }
                    char xb[256];
                    uint32_t xpos = (uint32_t)snprintf(xb, sizeof xb, "d35f8:");
                    for (uint32_t i = 0; i < 16u; i++)
                        xpos += (uint32_t)snprintf(xb + xpos, sizeof xb - xpos, " %08x", xv[i]);
                    setProperty("PS-pmu580-ctx2", xb);
                }
                {
                    // 0.46.29: segue D[0x1abc] (in 0.46.28 = 0x2bb4): contesto salvato dal trap,
                    // poi lo stack interrotto (in cima il $pc del trap) e la catena dei ritorni.
                    wr32(kPmuBase + 0x1c0u, (1u << 25) | 0x1abcu);
                    const uint32_t cptr = rd32(kPmuBase + 0x1c4u);
                    uint32_t pv[8] = {};
                    uint32_t ssp = 0;
                    if (cptr >= 0x100u && cptr < 0xff00u) {
                        wr32(kPmuBase + 0x1c0u, (1u << 25) | (cptr & 0xfffcu));
                        for (uint32_t i = 0; i < 8u; i++) pv[i] = rd32(kPmuBase + 0x1c4u);
                        ssp = pv[0];
                    }
                    char pb2[256];
                    uint32_t pp2 = (uint32_t)snprintf(pb2, sizeof pb2, "ptr=%04x", cptr);
                    for (uint32_t i = 0; i < 8u; i++) pp2 += (uint32_t)snprintf(pb2 + pp2, sizeof pb2 - pp2, " %08x", pv[i]);
                    setProperty("PS-pmu580-ctxptr", pb2);
                    char ib3[320];
                    uint32_t ip3 = (uint32_t)snprintf(ib3, sizeof ib3, "sp=%04x:", ssp);
                    if (ssp >= 0x100u && ssp <= 0xfe00u) {
                        wr32(kPmuBase + 0x1c0u, (1u << 25) | (ssp & 0xfffcu));
                        for (uint32_t i = 0; i < 24u; i++) ip3 += (uint32_t)snprintf(ib3 + ip3, sizeof ib3 - ip3, " %08x", rd32(kPmuBase + 0x1c4u));
                    }
                    setProperty("PS-pmu580-stk-irq", ib3);
                    // 0.46.29: struct corrente D[0x1c34] (=0xf90) e tabella handler (0x1ad0 count, 0x1ad4 entry x0x14)
                    char fb[256];
                    uint32_t fp = (uint32_t)snprintf(fb, sizeof fb, "s0f90:");
                    wr32(kPmuBase + 0x1c0u, (1u << 25) | 0x0f90u);
                    for (uint32_t i = 0; i < 16u; i++) fp += (uint32_t)snprintf(fb + fp, sizeof fb - fp, " %08x", rd32(kPmuBase + 0x1c4u));
                    setProperty("PS-pmu580-struct-f90", fb);
                    char hb[320];
                    uint32_t hp = (uint32_t)snprintf(hb, sizeof hb, "htab:");
                    wr32(kPmuBase + 0x1c0u, (1u << 25) | 0x1ad0u);
                    for (uint32_t i = 0; i < 21u; i++) hp += (uint32_t)snprintf(hb + hp, sizeof hb - hp, " %08x", rd32(kPmuBase + 0x1c4u));
                    setProperty("PS-pmu580-htab", hb);
                    // 0.46.29: VTLB delle pagine 0x5f..0x62 (il $pc del trap e' 0x5f58)
                    char vh3[160];
                    uint32_t vv3[4];
                    for (uint32_t i = 0; i < 4u; i++) {
                        wr32(kPmuBase + 0x140u, (3u << 24) | ((0x5fu + i) << 8));
                        vv3[i] = rd32(kPmuBase + 0x144u);
                    }
                    snprintf(vh3, sizeof vh3, "v5f=%08x v60=%08x v61=%08x v62=%08x", vv3[0], vv3[1], vv3[2], vv3[3]);
                    setProperty("PS-pmu580-vtlb-hi3", vh3);
                    // 0.46.30: bitmap classi D[0x1c44..0x1c50], bump D[0x1224], VTLB 0x63..0x66
                    {
                        uint32_t bmv[4];
                        for (uint32_t i = 0; i < 4u; i++) {
                            wr32(kPmuBase + 0x1c0u, (1u << 25) | ((0x1c44u + i * 4u) & 0xffffu));
                            bmv[i] = rd32(kPmuBase + 0x1c4u);
                        }
                        wr32(kPmuBase + 0x1c0u, (1u << 25) | 0x1224u);
                        const uint32_t bumpv = rd32(kPmuBase + 0x1c4u);
                        char bm2[200];
                        snprintf(bm2, sizeof bm2, "bmp=%08x %08x %08x %08x bump=%08x", bmv[0], bmv[1], bmv[2], bmv[3], bumpv);
                        setProperty("PS-pmu580-bmpost", bm2);
                        char vh4[160];
                        uint32_t vv4[4];
                        for (uint32_t i = 0; i < 4u; i++) {
                            wr32(kPmuBase + 0x140u, (3u << 24) | ((0x63u + i) << 8));
                            vv4[i] = rd32(kPmuBase + 0x144u);
                        }
                        snprintf(vh4, sizeof vh4, "v63=%08x v64=%08x v65=%08x v66=%08x", vv4[0], vv4[1], vv4[2], vv4[3]);
                        setProperty("PS-pmu580-vtlb-hi4", vh4);
                    }
                    // 0.46.31: bitmap completo (8 word), stato handler trap, dati 0x22ac
                    {
                        uint32_t bm8[8];
                        for (uint32_t i = 0; i < 8u; i++) {
                            wr32(kPmuBase + 0x1c0u, (1u << 25) | ((0x1c44u + i * 4u) & 0xffffu));
                            bm8[i] = rd32(kPmuBase + 0x1c4u);
                        }
                        char bb8[256];
                        uint32_t bp8 = (uint32_t)snprintf(bb8, sizeof bb8, "bm:");
                        for (uint32_t i = 0; i < 8u; i++) bp8 += (uint32_t)snprintf(bb8 + bp8, sizeof bb8 - bp8, " %08x", bm8[i]);
                        setProperty("PS-pmu580-bm8", bb8);
                        const uint32_t ad3[8] = { 0x1b24u, 0x1ad0u, 0x1accu, 0x1b88u, 0x1ac0u, 0x1ac4u, 0x22acu, 0x22b0u };
                        uint32_t av3[8];
                        for (uint32_t i = 0; i < 8u; i++) {
                            wr32(kPmuBase + 0x1c0u, (1u << 25) | (ad3[i] & 0xffffu));
                            av3[i] = rd32(kPmuBase + 0x1c4u);
                        }
                        char ab3[256];
                        snprintf(ab3, sizeof ab3, "1b24=%08x 1ad0=%08x 1acc=%08x 1b88=%08x 1ac0=%08x 1ac4=%08x 22ac=%08x 22b0=%08x",
                                 av3[0], av3[1], av3[2], av3[3], av3[4], av3[5], av3[6], av3[7]);
                        setProperty("PS-pmu580-st31", ab3);
                    }
                }
                {
                    // 0.46.21: registri interrupt / timer / breakpoint del falcon (per capire il cause 0x10)
                    const uint32_t ra[16] = { 0x08u, 0x0cu, 0x10u, 0x14u, 0x18u, 0x1cu, 0x20u, 0x24u,
                                              0x28u, 0x38u, 0x98u, 0x9cu, 0xb0u, 0xb4u, 0xb8u, 0xa4u };
                    char ib2[256];
                    uint32_t ip2 = (uint32_t)snprintf(ib2, sizeof ib2, "r:");
                    for (uint32_t i = 0; i < 16u; i++) {
                        const uint32_t v = rd32(kPmuBase + ra[i]);
                        ip2 += (uint32_t)snprintf(ib2 + ip2, sizeof ib2 - ip2, " %02x=%08x", ra[i], v);
                    }
                    setProperty("PS-pmu580-irqregs", ib2);
                }
                uint32_t sv[16];
                for (uint32_t i = 0; i < 16u; i++) {
                    wr32(kPmuBase + 0x1c0u, (1u << 25) | ((0x6088u + i * 4u) & 0xffffu));
                    sv[i] = rd32(kPmuBase + 0x1c4u);
                }
                char sb[256];
                uint32_t spos = (uint32_t)snprintf(sb, sizeof sb, "stk6088:");
                for (uint32_t i = 0; i < 16u; i++)
                    spos += (uint32_t)snprintf(sb + spos, sizeof sb - spos, " %08x", sv[i]);
                setProperty("PS-pmu580-stk", sb);
            }
            {
                // 0.46.14: risolve la contraddizione vtlb/pagina: PTLB per phys 0x39..0x5a, VTLB per virt 0x39..0x5a,
                // e prima parola della pagina fisica (CODE window) per phys 0x39..0x5a + globals/stato slot
                char p1[256], p2[256];
                uint32_t pos1 = (uint32_t)snprintf(p1, sizeof p1, "ptlb:");
                for (uint32_t pg = 0x39u; pg <= 0x47u; pg++) {
                    wr32(kPmuBase + 0x140u, (2u << 24) | pg);
                    const uint32_t r = rd32(kPmuBase + 0x144u);
                    pos1 += (uint32_t)snprintf(p1 + pos1, sizeof p1 - pos1, " %02x:%04x/%u", pg, (r >> 8) & 0xffffu, (r >> 24) & 7u);
                }
                setProperty("PS-pmu580-ptlb1", p1);
                uint32_t pos2 = (uint32_t)snprintf(p2, sizeof p2, "ptlb:");
                for (uint32_t pg = 0x48u; pg <= 0x5au; pg++) {
                    wr32(kPmuBase + 0x140u, (2u << 24) | pg);
                    const uint32_t r = rd32(kPmuBase + 0x144u);
                    pos2 += (uint32_t)snprintf(p2 + pos2, sizeof p2 - pos2, " %02x:%04x/%u", pg, (r >> 8) & 0xffffu, (r >> 24) & 7u);
                }
                setProperty("PS-pmu580-ptlb2", p2);
                char v1[256], v2[256];
                uint32_t q1 = (uint32_t)snprintf(v1, sizeof v1, "vtlb:");
                for (uint32_t vp = 0x39u; vp <= 0x47u; vp++) {
                    wr32(kPmuBase + 0x140u, (3u << 24) | (vp << 8));
                    q1 += (uint32_t)snprintf(v1 + q1, sizeof v1 - q1, " %02x:%08x", vp, rd32(kPmuBase + 0x144u));
                }
                setProperty("PS-pmu580-vtlb1", v1);
                uint32_t q2 = (uint32_t)snprintf(v2, sizeof v2, "vtlb:");
                for (uint32_t vp = 0x48u; vp <= 0x5au; vp++) {
                    wr32(kPmuBase + 0x140u, (3u << 24) | (vp << 8));
                    q2 += (uint32_t)snprintf(v2 + q2, sizeof v2 - q2, " %02x:%08x", vp, rd32(kPmuBase + 0x144u));
                }
                setProperty("PS-pmu580-vtlb2", v2);
                char w1[256], w2[256];
                uint32_t r1 = (uint32_t)snprintf(w1, sizeof w1, "pgw0:");
                for (uint32_t pg = 0x39u; pg <= 0x47u; pg++) {
                    wr32(kPmuBase + 0x180u, (1u << 25) | (pg << 8));
                    r1 += (uint32_t)snprintf(w1 + r1, sizeof w1 - r1, " %02x:%08x", pg, rd32(kPmuBase + 0x184u));
                }
                setProperty("PS-pmu580-pgw0a", w1);
                uint32_t r2 = (uint32_t)snprintf(w2, sizeof w2, "pgw0:");
                for (uint32_t pg = 0x48u; pg <= 0x5au; pg++) {
                    wr32(kPmuBase + 0x180u, (1u << 25) | (pg << 8));
                    r2 += (uint32_t)snprintf(w2 + r2, sizeof w2 - r2, " %02x:%08x", pg, rd32(kPmuBase + 0x184u));
                }
                setProperty("PS-pmu580-pgw0b", w2);
                const uint32_t ga[12] = { 0x1c08u, 0x226cu, 0x1c3cu, 0x1c40u, 0x1c44u, 0x1c64u, 0x1c68u, 0x1c6cu, 0x1c70u, 0x1c74u, 0x1c78u, 0x1c7cu };
                uint32_t gv[12];
                for (uint32_t i = 0; i < 12u; i++) {
                    wr32(kPmuBase + 0x1c0u, (1u << 25) | (ga[i] & 0xffffu));
                    gv[i] = rd32(kPmuBase + 0x1c4u);
                }
                char gb[256];
                snprintf(gb, sizeof gb, "d1c08=%08x d226c=%08x | st3c:%08x %08x %08x | st64:%08x %08x %08x %08x %08x %08x %08x",
                         gv[0], gv[1], gv[2], gv[3], gv[4], gv[5], gv[6], gv[7], gv[8], gv[9], gv[10], gv[11]);
                setProperty("PS-pmu580-glob", gb);
            }
            {
                // 0.46.15: class2 (virt 0x5b..0x5d) e 0x5e: VTLB hit? + confronto automatico
                // del contenuto delle pagine (CODE window) con il blob WPR (0x1100 + virt*0x100)
                char vh[192];
                uint32_t vv[4];
                for (uint32_t i = 0; i < 4u; i++) {
                    wr32(kPmuBase + 0x140u, (3u << 24) | ((0x5bu + i) << 8));
                    vv[i] = rd32(kPmuBase + 0x144u);
                }
                snprintf(vh, sizeof vh, "v5b=%08x v5c=%08x v5d=%08x v5e=%08x", vv[0], vv[1], vv[2], vv[3]);
                setProperty("PS-pmu580-vtlb-hi", vh);
                {
                    // 0.46.18: probe VTLB per virt 0x116, 0x124, 0x12d (classe 0x22 pre-caricata) e 0x311 (stub)
                    const uint32_t vp2[4] = { 0x116u, 0x124u, 0x12du, 0x311u };
                    uint32_t vv2[4];
                    for (uint32_t i = 0; i < 4u; i++) {
                        wr32(kPmuBase + 0x140u, (3u << 24) | (vp2[i] << 8));
                        vv2[i] = rd32(kPmuBase + 0x144u);
                    }
                    char vh2[160];
                    snprintf(vh2, sizeof vh2, "v116=%08x v124=%08x v12d=%08x v311=%08x", vv2[0], vv2[1], vv2[2], vv2[3]);
                    setProperty("PS-pmu580-vtlb-hi2", vh2);
                }
                {
                    // 0.46.19: VTLB delle 18 pagine della classe 0x62 (0x2ca..0x2db) caricate dal loader
                    // (dove gira il pc del secondo trap 0x2d0d0) + flag usable/busy/secret
                    char v3[256];
                    uint32_t q3 = (uint32_t)snprintf(v3, sizeof v3, "c62:");
                    for (uint32_t vp = 0x2cau; vp <= 0x2dbu; vp++) {
                        wr32(kPmuBase + 0x140u, (3u << 24) | (vp << 8));
                        q3 += (uint32_t)snprintf(v3 + q3, sizeof v3 - q3, " %02x:%08x", vp, rd32(kPmuBase + 0x144u));
                    }
                    setProperty("PS-pmu580-vtlb-c62", v3);
                }
                if (fWpr) {
                    const uint8_t *w = (const uint8_t *)fWpr->getBytesNoCopy();
                    const uint32_t wn = fWpr->getLength();
                    uint32_t match = 0, nonzero = 0, mismatch = 0;
                    char mm[256];
                    uint32_t mp = (uint32_t)snprintf(mm, sizeof mm, "mm:");
                    for (uint32_t pg = 0x39u; pg <= 0x5au; pg++) {
                        wr32(kPmuBase + 0x140u, (2u << 24) | pg);
                        const uint32_t pr = rd32(kPmuBase + 0x144u);
                        const uint32_t vp = (pr >> 8) & 0xffffu;
                        wr32(kPmuBase + 0x180u, (1u << 25) | (pg << 8));
                        const uint32_t got = rd32(kPmuBase + 0x184u);
                        const uint32_t off = 0x1100u + vp * 0x100u;
                        const uint32_t exp = (off + 4u <= wn) ? le32(w, off) : 0u;
                        if (got) nonzero++;
                        if (got == exp) match++;
                        else {
                            mismatch++;
                            if (mismatch <= 4u)
                                mp += (uint32_t)snprintf(mm + mp, sizeof mm - mp, " p%02x/v%02x=%08x/%08x", pg, vp, got, exp);
                        }
                    }
                    char m2[352];
                    snprintf(m2, sizeof m2, "match=%u/34 nonzero=%u mismatch=%u |%s", match, nonzero, mismatch, mm);
                    setProperty("PS-pmu580-pgwmatch", m2);
                }
            }
            uint8_t vrb[16] = {};
            pmu580VramReadBytes(0x7fec4400u, vrb, 16u);
            const uint32_t *vw = (const uint32_t *)vrb;
            char vb[160];
            snprintf(vb, sizeof vb, "%08x %08x %08x %08x exp=%08x", vw[0], vw[1], vw[2], vw[3], 0x1e02708fu);
            setProperty("PS-pmu580-vram-p44", vb);
        }
        {
            // 0.46.10: verifica che il blob WPR in VRAM (0x7fe00000 = ombra scritta da acrTest) sia ancora
            // intatto e che xcld possa leggerlo: confronto con fWpr + lettura regione WPR 0x7fec0000
            if (fWpr) {
                const uint8_t *w = (const uint8_t *)fWpr->getBytesNoCopy();
                const uint32_t sWin = rd32(NV_PBUS_BAR0_WINDOW);
                fPraminWin = 0xffffffffu;
                const uint32_t a_0    = pmu580VramRd(0x7fe00000u);          // WPR[0]
                const uint32_t a_1100 = pmu580VramRd(0x7fe01100u);          // WPR[0x1100] entry app
                const uint32_t a_4a00 = pmu580VramRd(0x7fe01100u + 0x3900u); // WPR[0x4a00] pagina virt 0x39
                const uint32_t a_5500 = pmu580VramRd(0x7fe01100u + 0x4400u); // WPR[0x5500] pagina virt 0x44
                const uint32_t b_0000 = pmu580VramRd(0x7fec0000u);
                const uint32_t b_1100 = pmu580VramRd(0x7fec1100u);
                const uint32_t b_4400 = pmu580VramRd(0x7fec4400u);
                wr32(NV_PBUS_BAR0_WINDOW, sWin); (void)rd32(NV_PBUS_BAR0_WINDOW); fPraminWin = 0xffffffffu;
                char vb[288];
                snprintf(vb, sizeof vb,
                         "ash0=%08x/%08x ash1100=%08x/%08x ash4a00=%08x/%08x ash5500=%08x/%08x | wpr0=%08x wpr1100=%08x wpr4400=%08x",
                         a_0, le32(w, 0), a_1100, le32(w, 0x1100), a_4a00, le32(w, 0x4a00), a_5500, le32(w, 0x5500),
                         b_0000, b_1100, b_4400);
                setProperty("PS-pmu580-vram-diag", vb);
            }
        }
        put32("PS-pmu580-halt-exci", rd32(kPmuBase + 0x0d0u));
        put32("PS-pmu580-uc-caps2", rd32(kPmuBase + 0x12cu));
        put32("PS-pmu580-uc-caps", rd32(kPmuBase + 0x108u));
        char dbuf[224];
        const uint32_t tidx = rd32(kPmuBase + 0x148u);
        uint32_t tnr = (tidx >> 16) & 0xffu;
        if (tnr > 32u) tnr = 32u;
        char tbuf[224], tbuf2[224]; uint32_t tpos = (uint32_t)snprintf(tbuf, sizeof tbuf, "tidx=%08x:", tidx);
        uint32_t tpos2 = (uint32_t)snprintf(tbuf2, sizeof tbuf2, "t2:");
        uint32_t tpcLast = 0;
        for (uint32_t ti = 0; ti < tnr; ti++) {
            wr32(kPmuBase + 0x148u, ti);
            const uint32_t tpc = rd32(kPmuBase + 0x14cu);
            if (ti == 0) tpcLast = tpc;
            if (ti < 16u) tpos += (uint32_t)snprintf(tbuf + tpos, sizeof tbuf - tpos, " %05x", tpc);
            else tpos2 += (uint32_t)snprintf(tbuf2 + tpos2, sizeof tbuf2 - tpos2, " %05x", tpc);
        }
        setProperty("PS-pmu580-tracepc", tbuf);
        if (tnr > 16u) setProperty("PS-pmu580-tracepc2", tbuf2);
        snprintf(dbuf, sizeof dbuf, "bar0err=%08x exterr=%08x@%08x ctx=%08x cur=%08x nxt=%08x dmactl=%08x bootvec=%08x irq=%08x tc0=%08x tc1=%08x tpc=%05x(%u)",
                 rd32(kPmuBase + 0x7b0u), rd32(kPmuBase + 0x16cu), rd32(kPmuBase + 0x168u),
                 rd32(kPmuBase + 0x0dcu), rd32(kPmuBase + 0x050u), rd32(kPmuBase + 0x054u),
                 rd32(kPmuBase + 0x10cu), rd32(kPmuBase + 0x104u), irqStat,
                 rd32(kPmuBase + 0xe00u), rd32(kPmuBase + 0xe04u), tpcLast, tnr);
        setProperty("PS-pmu580-halt-diag", dbuf);
        char dbuf2[256];
        wr32(kPmuBase + 0x1c0u, (1u << 25) | (argsOff & 0xffffu));
        uint32_t ar[12];
        for (uint32_t ai = 0; ai < 12u; ai++) ar[ai] = rd32(kPmuBase + 0x1c4u);
        snprintf(dbuf2, sizeof dbuf2, "mbox=[%08x %08x %08x %08x] dbg=[%08x %08x %08x %08x] msgq=%u/%u cmdq1=%u",
                 rd32(kPmuBase + 0x450u), rd32(kPmuBase + 0x454u), rd32(kPmuBase + 0x458u), rd32(kPmuBase + 0x45cu),
                 rd32(kPmuBase + 0x5c0u), rd32(kPmuBase + 0x5c4u), rd32(kPmuBase + 0x5c8u), rd32(kPmuBase + 0x5ccu),
                 msgHead, rd32(kPmuBase + PMU580_FLCN_REG_MSGQ_TAIL), rd32(kPmuBase + 0x4a4u));
        setProperty("PS-pmu580-halt-diag2", dbuf2);
        const uint32_t sWinD = rd32(NV_PBUS_BAR0_WINDOW);
        fPraminWin = 0xffffffffu;
        const uint32_t ssHdr0 = pmu580VramRd(kPmu580SsBase + PMU580_SS_OFF_HDR);
        const uint32_t ssMsg0 = pmu580VramRd(kPmu580SsBase + PMU580_SS_OFF_MSGQ);
        wr32(NV_PBUS_BAR0_WINDOW, sWinD); (void)rd32(NV_PBUS_BAR0_WINDOW); fPraminWin = 0xffffffffu;
        char dbuf3[256];
        snprintf(dbuf3, sizeof dbuf3, "mmuf=%08x tmr=%08x os=%08x/%08x ss=%08x/%08x ar7..11=[%08x %08x %08x %08x %08x]",
                 rd32(NV_PFIFO_MMU_FAULT_ID), rd32(0x009400u), rd32(kPmuBase + 0x080u), rd32(kPmuBase + 0x084u),
                 ssHdr0, ssMsg0, ar[7], ar[8], ar[9], ar[10], ar[11]);
        setProperty("PS-pmu580-halt-diag3", dbuf3);
        {
            // 0.46.4: dopo lo start, il bootloader ha caricato l'app in IMEM[0] (codice) / DMEM[0]?
            wr32(kPmuBase + 0x180u, (1u << 25) | 0u);
            const uint32_t j0 = rd32(kPmuBase + 0x184u), j1 = rd32(kPmuBase + 0x184u);
            wr32(kPmuBase + 0x1c0u, (1u << 25) | 0u);
            const uint32_t k0 = rd32(kPmuBase + 0x1c4u), k1 = rd32(kPmuBase + 0x1c4u);
            char jb[112];
            snprintf(jb, sizeof jb, "imem0=[%08x %08x] dmem0=[%08x %08x]", j0, j1, k0, k1);
            setProperty("PS-pmu580-post-diag", jb);
        }
        setProperty("PS-pmu580-state", halted ? "boot-halted" : "boot-timeout");
        out[0] = 0; out[1] = halted ? 1 : 2; out[2] = rd32(kPmuBase + 0x040u); out[3] = irqStat;
        (void)pmu580RestorePreOs();
        return kIOReturnTimeout;
    }

    // Parse INIT message from super-surface MSGQ (with 0..0x40000 fallback scan)
    const uint32_t savedWin = rd32(NV_PBUS_BAR0_WINDOW);
    fPraminWin = 0xffffffffu;
    uint32_t msgqOff = PMU580_SS_OFF_MSGQ;
    uint32_t raw[16] = {};
    for (uint32_t i = 0; i < 16u; i++) raw[i] = pmu580VramRd(kPmu580SsBase + msgqOff + i * 4u);
    if ((raw[0] & 0xffffu) == 0u) {
        for (uint32_t scan = 0; scan < 0x40000u; scan += 64u) {
            const uint32_t w0 = pmu580VramRd(kPmu580SsBase + scan);
            const uint8_t uid = (uint8_t)(w0 & 0xffu);
            const uint8_t sz  = (uint8_t)((w0 >> 8) & 0xffu);
            if ((uid == PMU580_UNIT_I2C || uid == PMU580_UNIT_INIT_DGPU || uid == PMU580_UNIT_INIT) &&
                sz >= 16u && sz <= 64u) {
                msgqOff = scan;
                for (uint32_t i = 0; i < 16u; i++) raw[i] = pmu580VramRd(kPmu580SsBase + msgqOff + i * 4u);
                break;
            }
        }
    }
    wr32(NV_PBUS_BAR0_WINDOW, savedWin);
    (void)rd32(NV_PBUS_BAR0_WINDOW);
    fPraminWin = 0xffffffffu;

    fPmu580MsgqOff = msgqOff;
    if (msgqOff < 2u * PMU580_SS_CMD_ELEMENTS * PMU580_SS_CMD_ELEMENT_SIZE) {
        fPmu580CmdqOff[0] = PMU580_SS_OFF_CMDQ(0);
        fPmu580CmdqOff[1] = PMU580_SS_OFF_CMDQ(1);
    } else {
        fPmu580CmdqOff[0] = msgqOff - 2u * 0x8000u;
        fPmu580CmdqOff[1] = msgqOff - 0x8000u;
    }
    fPmu580DmemHeapOff = raw[13];
    fPmu580DmemHeapSz  = (raw[8] >> 16) ? (raw[8] >> 16) : 2048u;
    wr32(kPmuBase + PMU580_FLCN_REG_MSGQ_TAIL, msgHead ? msgHead : 1u);
    wr32(kPmuBase + PMU580_FLCN_REG_IRQACK, PMU580_FLCN_REG_IRQSTAT_0x40);
    fPmu580Ready = true;

    put32("PS-pmu580-msgq-off", fPmu580MsgqOff);
    put32("PS-pmu580-dmem-heap-off", fPmu580DmemHeapOff);
    put32("PS-pmu580-dmem-heap-sz", fPmu580DmemHeapSz);
    put32("PS-pmu580-init-w0", raw[0]);
    setProperty("PS-pmu580-ready", "Yes");
    setProperty("PS-pmu580-state", "rtos-ready");
    PSLOG("PMU580: RTOS ready (init w0=0x%08x msgq=0x%x heap=0x%x/%u)", raw[0], fPmu580MsgqOff, fPmu580DmemHeapOff, fPmu580DmemHeapSz);
    out[0] = 1; out[1] = raw[0]; out[2] = fPmu580MsgqOff; out[3] = fPmu580DmemHeapOff;
    return kIOReturnSuccess;
}

IOReturn PascalGPU::pmu580Rpc(uint8_t qIdx, uint8_t unitId, uint8_t fn, uint8_t taskId,
                              void *rpcBuf, uint16_t rpcSize, bool inlineLayout, uint8_t *outStatus) {
    if (!fPmu580Ready || qIdx >= PMU580_SS_CMD_COUNT || !rpcBuf || rpcSize < PMU580_RPC_HDR_BYTES)
        return kIOReturnNotReady;
    uint8_t *slot = (uint8_t *)IOMalloc(PMU580_SS_CMD_ELEMENT_SIZE);
    if (!slot) return kIOReturnNoMemory;

    const uint32_t headReg = kPmuBase + PMU580_FLCN_REG_CMDQ_HEAD + (uint32_t)qIdx * 4u;
    const uint32_t tailReg = kPmuBase + PMU580_FLCN_REG_CMDQ_TAIL + (uint32_t)qIdx * 4u;
    const uint8_t head = (uint8_t)(rd32(headReg) % PMU580_SS_CMD_ELEMENTS);
    const uint8_t seq = fPmu580Seq++;
    if (fPmu580Seq == 0) fPmu580Seq = 1;

    if (pmu580_build_slot(slot, PMU580_SS_CMD_ELEMENT_SIZE, head, seq,
                          unitId, fn, taskId, rpcBuf, rpcSize, inlineLayout ? 1 : 0) != 0) {
        IOFree(slot, PMU580_SS_CMD_ELEMENT_SIZE);
        return kIOReturnBadArgument;
    }

    const uint32_t slotPhys = kPmu580SsBase + fPmu580CmdqOff[qIdx] + (uint32_t)head * PMU580_SS_CMD_ELEMENT_SIZE;
    const uint32_t savedWin = rd32(NV_PBUS_BAR0_WINDOW);
    fPraminWin = 0xffffffffu;
    pmu580VramWriteBytes(slotPhys, slot, PMU580_SS_CMD_ELEMENT_SIZE);
    OSSynchronizeIO();
    wr32(0x00070000u, 1u);
    (void)waitReg(0x00070000u, 1u, false, 2000);
    (void)tailReg;
    wr32(headReg, (uint32_t)((head + 1u) % PMU580_SS_CMD_ELEMENTS));

    IOReturn ret = kIOReturnTimeout;
    uint32_t lastMraw[8] = {};
    uint32_t msgSeen = 0;
    uint32_t lastCmdHead = rd32(headReg), lastCmdTail = rd32(tailReg);
    uint32_t lastMHead = rd32(kPmuBase + PMU580_FLCN_REG_MSGQ_HEAD);
    uint32_t lastMTail = rd32(kPmuBase + PMU580_FLCN_REG_MSGQ_TAIL);
    for (uint32_t t = 0; t < 20000u; t++) {
        if (rd32(kPmuBase + PMU580_FLCN_REG_CPUCTL) & PMU580_FLCN_REG_CPUCTL_HALT) { ret = kIOReturnIOError; break; }
        lastMHead = rd32(kPmuBase + PMU580_FLCN_REG_MSGQ_HEAD) % PMU580_SS_MSG_ELEMENTS;
        lastMTail = rd32(kPmuBase + PMU580_FLCN_REG_MSGQ_TAIL) % PMU580_SS_MSG_ELEMENTS;
        if (lastMHead != lastMTail) {
            pmu580_rpc_msg msg;
            pmu580VramReadBytes(kPmu580SsBase + fPmu580MsgqOff + lastMTail * PMU580_SS_MSG_ELEMENT_SIZE, lastMraw, sizeof(lastMraw));
            memcpy(&msg, lastMraw, sizeof(msg));
            msgSeen++;
            wr32(kPmuBase + PMU580_FLCN_REG_MSGQ_TAIL, (lastMTail + 1u) % PMU580_SS_MSG_ELEMENTS);
            wr32(kPmuBase + PMU580_FLCN_REG_IRQACK, PMU580_FLCN_REG_IRQSTAT_0x40);
            if (msg.hdr.ctrl_flags & 0x04u)
                continue;
            uint8_t rseq = msg.hdr.seq_id;
            if (msg.hdr.unit_id == PMU580_UNIT_INIT_DGPU) {
                if (msg.hdr.ctrl_flags || msg.hdr.seq_id) continue;
                if (msg.hdr.size != 0x18u || lastMraw[1] != 0x040f00u) continue;
                rseq = (uint8_t)(lastMraw[5] & 0xffu);
            }
            if (rseq != seq) continue;
            if (msg.hdr.unit_id == PMU580_UNIT_RC) { ret = kIOReturnUnsupported; break; }
            if (msg.hdr.unit_id != unitId && msg.hdr.unit_id != PMU580_UNIT_INIT_DGPU) continue;
            pmu580VramReadBytes(slotPhys + PMU580_FBQ_HDR_BYTES, rpcBuf, rpcSize);
            const auto *rh = (const pmu580_rpc_hdr *)rpcBuf;
            if (outStatus) *outStatus = rh->flcn_status;
            ret = (rh->flcn_status == 0u) ? kIOReturnSuccess : kIOReturnIOError;
            break;
        }
        IODelay(100);
    }
    if (ret != kIOReturnSuccess) {
        lastCmdHead = rd32(headReg); lastCmdTail = rd32(tailReg);
        lastMHead = rd32(kPmuBase + PMU580_FLCN_REG_MSGQ_HEAD);
        lastMTail = rd32(kPmuBase + PMU580_FLCN_REG_MSGQ_TAIL);
        char rdb[224];
        snprintf(rdb, sizeof rdb, "ret=%08x u=%u fn=%u seq=%u seen=%u cmdq=%u/%u msgq=%u/%u cpuctl=%08x exci=%08x bar0err=%08x irq=%08x",
                 (uint32_t)ret, unitId, fn, seq, msgSeen, lastCmdHead, lastCmdTail, lastMHead, lastMTail,
                 rd32(kPmuBase + PMU580_FLCN_REG_CPUCTL), rd32(kPmuBase + 0x0d0u),
                 rd32(kPmuBase + 0x7b0u), rd32(kPmuBase + PMU580_FLCN_REG_IRQSTAT));
        setProperty("PS-pmu580-rpc-diag", rdb);
        char mbuf[160];
        snprintf(mbuf, sizeof mbuf, "%08x %08x %08x %08x %08x %08x %08x %08x",
                 lastMraw[0], lastMraw[1], lastMraw[2], lastMraw[3],
                 lastMraw[4], lastMraw[5], lastMraw[6], lastMraw[7]);
        setProperty("PS-pmu580-rpc-msg", mbuf);
        uint32_t sraw[8] = {};
        pmu580VramReadBytes(slotPhys, sraw, sizeof(sraw));
        char sbuf[160];
        snprintf(sbuf, sizeof sbuf, "%08x %08x %08x %08x %08x %08x %08x %08x",
                 sraw[0], sraw[1], sraw[2], sraw[3], sraw[4], sraw[5], sraw[6], sraw[7]);
        setProperty("PS-pmu580-rpc-slot", sbuf);
        const uint32_t tidx = rd32(kPmuBase + 0x148u);
        uint32_t tnr = (tidx >> 16) & 0xffu; if (tnr > 16u) tnr = 16u;
        char tbuf[224]; uint32_t tpos = (uint32_t)snprintf(tbuf, sizeof tbuf, "tidx=%08x:", tidx);
        for (uint32_t ti = 0; ti < tnr; ti++) {
            wr32(kPmuBase + 0x148u, ti);
            tpos += (uint32_t)snprintf(tbuf + tpos, sizeof tbuf - tpos, " %05x", rd32(kPmuBase + 0x14cu));
        }
        setProperty("PS-pmu580-rpc-tpc", tbuf);
    }
    wr32(NV_PBUS_BAR0_WINDOW, savedWin);
    (void)rd32(NV_PBUS_BAR0_WINDOW);
    fPraminWin = 0xffffffffu;
    IOFree(slot, PMU580_SS_CMD_ELEMENT_SIZE);
    return ret;
}

const char *PascalGPU::pmu580AcrInitWpr() {
    uint8_t rpc[24] = {};
    pmu580_rpc_hdr_init((pmu580_rpc_hdr *)rpc, PMU580_UNIT_ACR, PMU580_ACR_RPC_INIT_WPR_REGION, 0);
    wrLe32(rpc, 16u, 1u); // wpr_region_id = 1
    wrLe32(rpc, 20u, 0u); // wpr_offset = 0
    uint8_t st = 0xff;
    IOReturn r = pmu580Rpc(1, PMU580_UNIT_ACR, PMU580_ACR_RPC_INIT_WPR_REGION, 0, rpc, sizeof(rpc), false, &st);
    put32("PS-pmu580-init-wpr-st", st);
    if (r != kIOReturnSuccess || st != 0u) return "PMU580 ACR INIT_WPR_REGION failed";
    return nullptr;
}

const char *PascalGPU::pmu580AcrBootstrapGr() {
    {
        uint8_t rpc[32] = {};
        pmu580_rpc_hdr_init((pmu580_rpc_hdr *)rpc, PMU580_UNIT_ACR, PMU580_ACR_RPC_BOOTSTRAP_GR, 0);
        wrLe32(rpc, 16u, (1u << 2) | (1u << 3)); // falcon_id_mask
        wrLe32(rpc, 20u, 1u);                    // flags = RESET_YES
        uint8_t st = 0xff;
        IOReturn r = pmu580Rpc(1, PMU580_UNIT_ACR, PMU580_ACR_RPC_BOOTSTRAP_GR, 0, rpc, 24u, false, &st);
        put32("PS-fecs-pmu-gr-st", st);
        if (r == kIOReturnSuccess && st == 0u) {
            strK("fecs", "pmu-boot", "BOOTSTRAP_GR ok");
            return nullptr;
        }
    }
    static const uint32_t ids[2] = { 2u, 3u };
    for (uint32_t k = 0; k < 2u; k++) {
        uint8_t rpc[36] = {};
        pmu580_rpc_hdr_init((pmu580_rpc_hdr *)rpc, PMU580_UNIT_ACR, PMU580_ACR_RPC_BOOTSTRAP_FALCON, 0);
        wrLe32(rpc, 16u, ids[k]); // falcon_id
        wrLe32(rpc, 20u, 1u);     // flags = RESET_YES
        uint8_t st = 0xff;
        IOReturn r = pmu580Rpc(1, PMU580_UNIT_ACR, PMU580_ACR_RPC_BOOTSTRAP_FALCON, 0, rpc, 24u, false, &st);
        put32(k == 0 ? "PS-fecs-pmu-fecs-st" : "PS-fecs-pmu-gpccs-st", st);
        if (r != kIOReturnSuccess || st != 0u) {
            strK("fecs", "pmu-boot", k == 0 ? "BOOTSTRAP_FALCON(FECS) failed" : "BOOTSTRAP_FALCON(GPCCS) failed");
            return k == 0 ? "PMU580 bootstrap FECS failed" : "PMU580 bootstrap GPCCS failed";
        }
    }
    strK("fecs", "pmu-boot", "BOOTSTRAP_FALCON FECS+GPCCS ok");
    setProperty("PS-pmu580-rpc-diag", "ok (fallback BOOTSTRAP_FALCON)");
    return nullptr;
}

IOReturn PascalGPU::pmu580Op(uint32_t op, uint32_t arg, uint64_t out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    if (!fMmio || !fCmdLock) return kIOReturnNotReady;
    IOLockLock(fCmdLock);
    IOReturn r = kIOReturnBadArgument;
    if (op == 0u) { // status & refresh read-only VIN/NAFLL telemetry
        pmu580ReadTelemetry();
        out[0] = fPmu580Ready ? 1u : 0u;
        out[1] = fPmu580DmemHeapOff;
        out[2] = rd32(PMU580_NAFLL_GPC_LUT_CFG_REG);
        out[3] = rd32(PMU580_NAFLL_GPC_LUT_CTL_REG);
        r = kIOReturnSuccess;
    } else if (op == 1u) { // boot PMU 580 LS RTOS (T3)
        r = pmu580Boot(out);
    } else if (op == 2u) { // ACR INIT_WPR_REGION RPC (T4a)
        uint8_t rpc[32] = {};
        pmu580_rpc_hdr_init((pmu580_rpc_hdr *)rpc, PMU580_UNIT_ACR, PMU580_ACR_RPC_INIT_WPR_REGION, 0);
        rpc[16] = 1; // region_id = 1
        uint8_t st = 0xff;
        r = pmu580Rpc(1, PMU580_UNIT_ACR, PMU580_ACR_RPC_INIT_WPR_REGION, 0, rpc, sizeof(rpc), false, &st);
        out[0] = (r == kIOReturnSuccess) ? 1u : 0u;
        out[1] = st;
        if (r != kIOReturnSuccess) (void)pmu580RestorePreOs();
    } else if (op == 3u) { // fail-closed restore VBIOS PRE_OS
        r = pmu580RestorePreOs();
        out[0] = (r == kIOReturnSuccess) ? 1u : 0u;
    } else if (op == 4u) { // VF_CHANGE_INJECT (T7/T8/V6.7), gated on ready + NAFLL LUT + Vcore safety + 2936.25 MHz ceiling
        const uint32_t lutCfg = rd32(PMU580_NAFLL_GPC_LUT_CFG_REG);
        const uint32_t lutCtl = rd32(PMU580_NAFLL_GPC_LUT_CTL_REG);
        if (!fPmu580Ready || lutCfg != PMU580_NAFLL_GPC_LUT_CFG_EXPECT || !(lutCtl & PMU580_NAFLL_GPC_LUT_EN_BIT)) {
            r = kIOReturnNotReady;
        } else if (arg < 600000u || arg > 2936250u) {
            r = kIOReturnBadArgument;
        } else {
            // V6.7/V6.11c/0.46.1: Ensure safe Vcore before raising GPC2CLK; >900 MHz requires >=800 mV (protects Tier 0 750 mV -> Tier 1 1595 MHz)
            uint32_t reqUv = 0u;
            if (arg > 2600000u)      reqUv = 1025000u;
            else if (arg > 2200000u) reqUv = 975000u;
            else if (arg > 1600000u) reqUv = 900000u;
            else if (arg > 900000u)  reqUv = 800000u;
            uint32_t curUv = pmu580ReadVcoreUv();
            if (reqUv > 0u && (curUv == 0u || curUv < reqUv)) {
                uint32_t afterUv = curUv;
                IOReturn vr = curUv ? pmu580SetVcoreUv(reqUv, &afterUv) : kIOReturnIOError;
                if (vr != kIOReturnSuccess) {
                    out[0] = 0; out[1] = 0xfe; out[2] = curUv; out[3] = reqUv;
                    IOLockUnlock(fCmdLock);
                    return vr;
                }
            }
            pmu580_clk_vf_change_inject inj;
            pmu580_vf_change_inject_init(&inj, arg);
            uint8_t st = 0xff;
            r = pmu580Rpc(1, PMU580_UNIT_CLK, PMU580_CLK_RPC_VF_CHANGE_INJECT, 0x1bu, &inj, sizeof(inj), true, &st);
            // V6.16: After frequency drops cleanly, step Vcore down to matching tier (if down-volt fails, keep higher Vcore safely)
            if (r == kIOReturnSuccess && st == 0) {
                uint32_t relaxUv = 0u;
                if (arg <= 1600000u)      relaxUv = 800000u;
                else if (arg <= 2200000u) relaxUv = 900000u;
                else if (arg <= 2600000u) relaxUv = 975000u;
                if (relaxUv > 0u) {
                    uint32_t nowUv = pmu580ReadVcoreUv();
                    if (nowUv > relaxUv + 25000u) {
                        uint32_t relaxedUv = nowUv;
                        (void)pmu580SetVcoreUv(relaxUv, &relaxedUv);
                    }
                }
            }
            out[0] = (r == kIOReturnSuccess) ? 1u : 0u;
            out[1] = st;
            out[2] = pmu580ReadVcoreUv();
            out[3] = rd32(PMU580_NAFLL_GPC_LUT_CTL_REG);
            if (r != kIOReturnSuccess) (void)pmu580RestorePreOs();
        }
    } else if (op == 5u) { // V6.6b: NAFLL board-object init (T6: VOLT + CLK SET/LOAD + LUT verify)
        r = pmu580NafllInit(out);
    } else if (op == 6u) { // V6.7: GP107 PWM Vcore get/set (arg=0 -> read only; arg=700000..1050000 -> set uV)
        uint32_t per = 0, duty = 0, plm = 0;
        uint32_t beforeUv = pmu580ReadVcoreUv(&per, &duty, &plm);
        if (arg == 0u) {
            out[0] = beforeUv; out[1] = per; out[2] = duty; out[3] = plm;
            r = kIOReturnSuccess;
        } else {
            uint32_t afterUv = beforeUv;
            r = pmu580SetVcoreUv(arg, &afterUv);
            out[0] = (r == kIOReturnSuccess) ? 1u : 0u;
            out[1] = beforeUv; out[2] = afterUv; out[3] = plm;
        }
    } else if (op == 7u) { // V6.8: GDDR5 MCLK probe (arg=0) or REFMPLL reclock (arg=405..1299 MHz)
        r = pmu580MclkControl(arg, out);
    }
    IOLockUnlock(fCmdLock);
    return r;
}

IOReturn PascalGPU::pmu580BoardObjSet(uint8_t unitId, uint32_t ssOff, const void *buf, uint32_t len,
                                      uint8_t clsId, uint16_t scratchLen) {
    if (!fPmu580Ready || !buf || !len || ssOff > PMU580_SS_SIZE || len > PMU580_SS_SIZE - ssOff)
        return kIOReturnBadArgument;
    const uint16_t rpcLen = (uint16_t)(20u + scratchLen);
    uint8_t *rpc = (uint8_t *)IOMalloc(rpcLen);
    if (!rpc) return kIOReturnNoMemory;
    bzero(rpc, rpcLen);
    pmu580_rpc_hdr_init((pmu580_rpc_hdr *)rpc, unitId, PMU580_BOARDOBJGRP_CMD_RPC, 0x1bu);
    rpc[16] = clsId;
    rpc[17] = PMU580_BOARDOBJGRP_CMD_SET;

    const uint32_t savedWin = rd32(NV_PBUS_BAR0_WINDOW);
    fPraminWin = 0xffffffffu;
    pmu580VramWriteBytes(kPmu580SsBase + ssOff, buf, len);
    OSSynchronizeIO();
    wr32(NV_PBUS_BAR0_WINDOW, savedWin);
    (void)rd32(NV_PBUS_BAR0_WINDOW);
    fPraminWin = 0xffffffffu;

    uint8_t st = 0xff;
    IOReturn r = pmu580Rpc(1, unitId, PMU580_BOARDOBJGRP_CMD_RPC, 0x1bu, rpc, rpcLen, true, &st);
    IOFree(rpc, rpcLen);
    return (r == kIOReturnSuccess && st == 0u) ? kIOReturnSuccess : (r ? r : kIOReturnIOError);
}

static bool pmu580DecodeVinV10(uint8_t id, uint32_t gpc0Raw, uint32_t deltaRaw, uint32_t *outSlope, uint32_t *outIcpt) {
    if (!gpc0Raw || gpc0Raw == 0xffffffffu) return false;
    const uint32_t gIcptQ2  = (((gpc0Raw >> 16) & 0xfffu) << 2) | ((gpc0Raw >> 14) & 0x3u);
    const uint32_t gSlopeQ10 = (((gpc0Raw >> 10) & 0xfu) << 10) | (gpc0Raw & 0x3ffu);
    uint32_t icpt  = (gIcptQ2 * 1000u) >> 2;
    uint32_t slope = (gSlopeQ10 * 1000u) >> 10;
    if (!slope) return false;
    if (id != 3u) {
        if (deltaRaw == 0xffffffffu) return false;
        const bool icptNeg  = (deltaRaw & (1u << 22)) != 0;
        const bool slopeNeg = (deltaRaw & (1u << 11)) != 0;
        uint32_t dIcpt = 0;
        if (id == 10u) { // SRAM
            const uint32_t q1 = (((deltaRaw >> 13) & 0x1ffu) << 1) | ((deltaRaw >> 12) & 0x1u);
            dIcpt = (q1 * 1000u) >> 1;
        } else {
            const uint32_t q2 = (((deltaRaw >> 14) & 0xffu) << 2) | ((deltaRaw >> 12) & 0x3u);
            dIcpt = (q2 * 1000u) >> 2;
        }
        const uint32_t dSlopeQ10 = (((deltaRaw >> 10) & 0x1u) << 10) | (deltaRaw & 0x3ffu);
        const uint32_t dSlope = (dSlopeQ10 * 1000u) >> 10;
        if (icptNeg)  { if (dIcpt > icpt) return false; icpt -= dIcpt; } else icpt += dIcpt;
        if (slopeNeg) { if (dSlope >= slope) return false; slope -= dSlope; } else slope += dSlope;
    }
    *outSlope = slope;
    *outIcpt = icpt;
    return true;
}

static inline void wrLe16(uint8_t *b, uint32_t off, uint16_t v) {
    b[off] = (uint8_t)v; b[off + 1] = (uint8_t)(v >> 8);
}

IOReturn PascalGPU::pmu580NafllInit(uint64_t out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    if (!fPmu580Ready || !fMmio) return kIOReturnNotReady;
    {
        const uint32_t curLutCfg = rd32(PMU580_NAFLL_GPC_LUT_CFG_REG);
        const uint32_t curLutCtl = rd32(PMU580_NAFLL_GPC_LUT_CTL_REG);
        if (curLutCfg == PMU580_NAFLL_GPC_LUT_CFG_EXPECT && (curLutCtl & PMU580_NAFLL_GPC_LUT_EN_BIT)) {
            out[0] = 1; out[1] = curLutCfg; out[2] = curLutCtl;
            setProperty("PS-pmu580-nafll", "ready");
            return kIOReturnSuccess;
        }
    }

    // 1. Decode live BAR0 VIN v10 calibration fuses (GPC0=3, GPC1=4, SRAM=10, SYS=0)
    const uint32_t gpc0Raw = rd32(0x021650u);
    const uint8_t  vinIds[4] = { 3u, 4u, 10u, 0u };
    const uint32_t vinRegs[4] = { 0x021650u, 0x021654u, 0x021668u, 0x02166cu };
    const uint32_t vinFllMask[4] = { 0x08u, 0x10u, 0x1du, 0x05u };
    uint32_t vinSlope[4] = {}, vinIcpt[4] = {};
    for (uint32_t i = 0; i < 4u; i++) {
        if (!pmu580DecodeVinV10(vinIds[i], gpc0Raw, rd32(vinRegs[i]), &vinSlope[i], &vinIcpt[i])) {
            setProperty("PS-pmu580-nafll", "vin-fuse-invalid");
            return kIOReturnIOError;
        }
    }

    const uint32_t clkDomMask = 0x0bu; // GPC2(0) | XBAR2(1) | SYS2(3)
    const uint32_t vinMask    = 0x0fu; // 4 active VIN devices

    // 2. VOLT board objects (MX350 VBIOS PSV: 675 kHz, period=160, step=6250 uV, settle=128 us, 700..1125 mV)
    uint8_t vdev[0x50] = {};
    vdev[0] = PMU580_BOARDOBJGRP_TYPE_E32; vdev[1] = 0xff; vdev[2] = PMU580_VOLT_CLASS_DEVICE;
    wrLe16(vdev, 4, 1); wrLe32(vdev, 8, 1u);
    vdev[0x10] = 3; // PWM
    wrLe32(vdev, 0x18, 128u); wrLe32(vdev, 0x1c, 700000u); wrLe32(vdev, 0x20, 1050000u);
    wrLe32(vdev, 0x24, 6250u); wrLe32(vdev, 0x2c, 160u); wrLe32(vdev, 0x30, 300000u);
    wrLe32(vdev, 0x34, 1000000u); wrLe32(vdev, 0x38, 4u); vdev[0x3c] = 0xff; wrLe32(vdev, 0x40, 0xffffffffu);

    uint8_t vrail[0x70] = {};
    vrail[0] = PMU580_BOARDOBJGRP_TYPE_E32; vrail[1] = 0xff; vrail[2] = PMU580_VOLT_CLASS_RAIL;
    wrLe16(vrail, 4, 1); wrLe32(vrail, 8, 1u); vrail[0x0c] = 1u; wrLe32(vrail, 0x10, 1u);
    vrail[0x20] = 2; // LOGIC rail
    memset(vrail + 0x28, 0xff, 8);
    vrail[0x30] = 0; vrail[0x31] = 0; vrail[0x32] = 0xff; vrail[0x33] = 0xff;
    wrLe32(vrail, 0x38, 1u); wrLe32(vrail, 0x3c, clkDomMask); wrLe32(vrail, 0x5c, vinMask);
    wrLe16(vrail, 0x66, 0xffff); wrLe16(vrail, 0x68, 0xffff);

    uint8_t vpol[0x30] = {};
    vpol[0] = PMU580_BOARDOBJGRP_TYPE_E32; vpol[1] = 0xff; vpol[2] = PMU580_VOLT_CLASS_POLICY;
    wrLe16(vpol, 4, 1); wrLe32(vpol, 8, 1u); vpol[0x10] = 1; // SINGLE_RAIL

    IOReturn r = pmu580BoardObjSet(PMU580_UNIT_VOLT, PMU580_SS_OFF_VOLT_DEV_SET, vdev, sizeof(vdev), PMU580_VOLT_CLASS_DEVICE, 0x40);
    if (r == kIOReturnSuccess) r = pmu580BoardObjSet(PMU580_UNIT_VOLT, PMU580_SS_OFF_VOLT_RAIL_SET, vrail, sizeof(vrail), PMU580_VOLT_CLASS_RAIL, 0x50);
    if (r == kIOReturnSuccess) r = pmu580BoardObjSet(PMU580_UNIT_VOLT, PMU580_SS_OFF_VOLT_RAIL_SET, vrail, sizeof(vrail), PMU580_VOLT_CLASS_RAIL, 0x50);
    if (r == kIOReturnSuccess) r = pmu580BoardObjSet(PMU580_UNIT_VOLT, PMU580_SS_OFF_VOLT_POL_SET, vpol, sizeof(vpol), PMU580_VOLT_CLASS_POLICY, 0x20);
    if (r == kIOReturnSuccess) {
        uint8_t vload[16] = {};
        uint8_t st = 0xff;
        pmu580_rpc_hdr_init((pmu580_rpc_hdr *)vload, PMU580_UNIT_VOLT, PMU580_VOLT_RPC_LOAD, 0x1bu);
        r = pmu580Rpc(1, PMU580_UNIT_VOLT, PMU580_VOLT_RPC_LOAD, 0x1bu, vload, sizeof(vload), true, &st);
        if (st != 0) r = kIOReturnIOError;
    }
    if (r != kIOReturnSuccess) {
        setProperty("PS-pmu580-nafll", "volt-init-failed");
        (void)pmu580RestorePreOs();
        return r;
    }

    // 3. CLK board objects (DOM, PROG, VIN, FLL, VFP)
    const uint32_t kDomLen = 0x70u + 4u * 0x190u;
    const uint32_t kProgLen = 0x30u + 3u * 0xb0u;
    const uint32_t kVinLen = 0x30u + 4u * 0x40u;
    const uint32_t kFllLen = 0x30u + 4u * 0x40u;
    const uint32_t kVfpLen = 0x110u + PMU580_NAFLL_LUT_ENTRIES * 0x20u;
    uint8_t *domBuf  = (uint8_t *)IOMalloc(kDomLen);
    uint8_t *progBuf = (uint8_t *)IOMalloc(kProgLen);
    uint8_t *vinBuf  = (uint8_t *)IOMalloc(kVinLen);
    uint8_t *fllBuf  = (uint8_t *)IOMalloc(kFllLen);
    uint8_t *vfpBuf  = (uint8_t *)IOMalloc(kVfpLen);
    if (!domBuf || !progBuf || !vinBuf || !fllBuf || !vfpBuf) {
        if (domBuf) IOFree(domBuf, kDomLen);
        if (progBuf) IOFree(progBuf, kProgLen);
        if (vinBuf) IOFree(vinBuf, kVinLen);
        if (fllBuf) IOFree(fllBuf, kFllLen);
        if (vfpBuf) IOFree(vfpBuf, kVfpLen);
        (void)pmu580RestorePreOs();
        return kIOReturnNoMemory;
    }
    bzero(domBuf, kDomLen); bzero(progBuf, kProgLen); bzero(vinBuf, kVinLen); bzero(fllBuf, kFllLen); bzero(vfpBuf, kVfpLen);

    // CLK_DOM
    domBuf[0] = PMU580_BOARDOBJGRP_TYPE_E32; domBuf[1] = 0xff; domBuf[2] = PMU580_CLK_CLASS_DOMAIN;
    wrLe16(domBuf, 4, 4); wrLe32(domBuf, 8, clkDomMask); wrLe32(domBuf, 12, clkDomMask);
    wrLe16(domBuf, 20, 1000); domBuf[26] = 0xff; domBuf[27] = 0xff; domBuf[28] = 0x31;
    domBuf[31] = 1; domBuf[32] = 1; domBuf[36] = 1; domBuf[0x51] = 2; memset(domBuf + 0x52, 0xff, 14);
    uint8_t *s = domBuf + 0x70u; // slot 0 GPC2CLK
    s[0] = 5; wrLe32(s, 4, 0x0du); wrLe32(s, 8, PMU580_CLK_DOMAIN_GPC2CLK);
    s[12] = 1; s[13] = 1; s[0x18] = 1; s[0x54] = 1; s[0x55] = 1; wrLe32(s, 0x5c, clkDomMask & ~1u);
    s = domBuf + 0x70u + 1u * 0x190u; // slot 1 XBAR2CLK
    s[0] = 6; wrLe32(s, 4, 0x0eu); wrLe32(s, 8, PMU580_CLK_DOMAIN_XBAR2CLK);
    s[12] = 1; s[13] = 1; s[0x18] = 1; s[0x1c] = 1; s[0x1d] = 1; s[0x54] = 2; s[0x55] = 2;
    s = domBuf + 0x70u + 3u * 0x190u; // slot 3 SYS2CLK
    s[0] = 6; wrLe32(s, 4, 0x0fu); wrLe32(s, 8, PMU580_CLK_DOMAIN_SYS2CLK);
    s[12] = 1; s[13] = 1; s[0x18] = 1; s[0x1c] = 2; s[0x1d] = 2; s[0x54] = 4; s[0x55] = 4;

    // CLK_PROG
    progBuf[0] = PMU580_BOARDOBJGRP_TYPE_E255; progBuf[1] = 0xff; progBuf[2] = PMU580_CLK_CLASS_PROG;
    wrLe16(progBuf, 4, 3); wrLe32(progBuf, 8, 0x7u); progBuf[0x28] = 2; progBuf[0x29] = 1;
    s = progBuf + 0x30u; // entry 0 GPC2CLK master
    s[0] = 3; s[6] = 2; wrLe16(s, 8, 4000); s[0x0d] = 1; s[0x0f] = 0xff;
    wrLe16(s, 0x10, 0); wrLe16(s, 0x12, PMU580_NAFLL_LUT_ENTRIES - 1);
    wrLe32(s, 0x50, 500000u); wrLe32(s, 0x54, 48u); wrLe32(s, 0x58, 117u);
    s[0x5d] = 1; s[0x5e] = 98; s[0x5f] = 3; s[0x60] = 90;
    s = progBuf + 0x30u + 0xb0u; s[0] = 1; s[6] = 2; wrLe16(s, 8, 2910);
    s = progBuf + 0x30u + 2u * 0xb0u; s[0] = 1; s[6] = 2; wrLe16(s, 8, 2683);

    // CLK_VIN
    vinBuf[0] = PMU580_BOARDOBJGRP_TYPE_E32; vinBuf[1] = 3; vinBuf[2] = PMU580_CLK_CLASS_VIN_DEVICE;
    wrLe16(vinBuf, 4, 4); wrLe32(vinBuf, 8, vinMask); vinBuf[12] = 1; vinBuf[13] = 1; wrLe32(vinBuf, 16, vinMask);
    for (uint32_t i = 0; i < 4u; i++) {
        s = vinBuf + 0x30u + i * 0x40u;
        s[0] = 1; s[4] = vinIds[i]; s[5] = 0; s[7] = 1;
        wrLe32(s, 8, vinFllMask[i]); wrLe32(s, 0x18, vinSlope[i]); wrLe32(s, 0x1c, vinIcpt[i]);
    }

    // CLK_FLL (4 active entries from MX350 VBIOS: id=3,4 on GPC2; id=0 on SYS2; id=2 on XBAR2)
    const uint8_t  fllIds[4] = { 3u, 4u, 0u, 2u };
    const uint8_t  fllVinL[4] = { 0u, 1u, 3u, 3u };
    const uint32_t fllDom[4] = { PMU580_CLK_DOMAIN_GPC2CLK, PMU580_CLK_DOMAIN_GPC2CLK, PMU580_CLK_DOMAIN_SYS2CLK, PMU580_CLK_DOMAIN_XBAR2CLK };
    const uint32_t fllBcast[4] = { 0x03u, 0x00u, 0x04u, 0x08u };
    fllBuf[0] = PMU580_BOARDOBJGRP_TYPE_E32; fllBuf[1] = 1; fllBuf[2] = PMU580_CLK_CLASS_FLL_DEVICE;
    wrLe16(fllBuf, 4, 4); wrLe32(fllBuf, 8, 0x0fu); wrLe32(fllBuf, 12, 0x0du);
    wrLe32(fllBuf, 16, 6250u); wrLe32(fllBuf, 20, 550000u); fllBuf[24] = PMU580_NAFLL_LUT_ENTRIES;
    wrLe32(fllBuf, 28, 0x0fu); wrLe32(fllBuf, 32, 0u);
    for (uint32_t i = 0; i < 4u; i++) {
        s = fllBuf + 0x30u + i * 0x40u;
        s[0] = 1; s[4] = fllIds[i]; s[5] = 16; s[6] = fllVinL[i]; s[7] = 2; s[8] = 0;
        wrLe16(s, 10, 405); wrLe32(s, 12, 1u); wrLe32(s, 16, fllDom[i]);
        s[20] = 1; wrLe16(s, 22, 10); s[28] = 1; s[29] = 1; wrLe16(s, 30, 4000);
        s[32] = 0xff; s[34] = 0xff; s[35] = 0; s[36] = 1; wrLe32(s, 40, fllBcast[i]);
    }

    // CLK_VFP (80 LUT entries, 550 mV + i * 6.25 mV -> 550.00..1043.75 mV for full P0 boost)
    vfpBuf[0] = 5; vfpBuf[1] = 0xff; vfpBuf[2] = PMU580_CLK_CLASS_VF_POINT;
    wrLe16(vfpBuf, 4, PMU580_NAFLL_LUT_ENTRIES);
    wrLe32(vfpBuf, 8, 0xffffffffu); wrLe32(vfpBuf, 12, 0xffffffffu); wrLe32(vfpBuf, 16, 0x0000ffffu);
    for (uint32_t i = 0; i < PMU580_NAFLL_LUT_ENTRIES; i++) {
        s = vfpBuf + 0x110u + i * 0x20u;
        s[0] = 3; s[4] = 0; s[5] = 0; wrLe32(s, 8, 550000u + i * 6250u);
    }

    r = pmu580BoardObjSet(PMU580_UNIT_CLK, PMU580_SS_OFF_CLK_DOM_SET, domBuf, kDomLen, PMU580_CLK_CLASS_DOMAIN, 0x190);
    if (r == kIOReturnSuccess) r = pmu580BoardObjSet(PMU580_UNIT_CLK, PMU580_SS_OFF_CLK_PROG_SET, progBuf, kProgLen, PMU580_CLK_CLASS_PROG, 0xb0);
    if (r == kIOReturnSuccess) r = pmu580BoardObjSet(PMU580_UNIT_CLK, PMU580_SS_OFF_CLK_VIN_SET, vinBuf, kVinLen, PMU580_CLK_CLASS_VIN_DEVICE, 0x40);
    if (r == kIOReturnSuccess) r = pmu580BoardObjSet(PMU580_UNIT_CLK, PMU580_SS_OFF_CLK_FLL_SET, fllBuf, kFllLen, PMU580_CLK_CLASS_FLL_DEVICE, 0x40);
    if (r == kIOReturnSuccess) r = pmu580BoardObjSet(PMU580_UNIT_CLK, PMU580_SS_OFF_CLK_VFP_SET, vfpBuf, kVfpLen, PMU580_CLK_CLASS_VF_POINT, 0x110);

    IOFree(domBuf, kDomLen); IOFree(progBuf, kProgLen); IOFree(vinBuf, kVinLen);
    IOFree(fllBuf, kFllLen); IOFree(vfpBuf, kVfpLen);

    // 4. CLK LOAD sequence: VIN -> DOMAIN -> FLL
    const uint8_t  loadFeat[3] = { PMU580_CLK_LOAD_FEATURE_VIN, PMU580_CLK_LOAD_FEATURE_DOMAIN, PMU580_CLK_LOAD_FEATURE_FLL };
    const uint32_t loadAct[3]  = { PMU580_CLK_LOAD_ACTION_VIN_LOAD, 0u, PMU580_CLK_LOAD_ACTION_FLL_LUT_PROG };
    for (uint32_t i = 0; i < 3u && r == kIOReturnSuccess; i++) {
        uint8_t rpc[16 + 32] = {};
        uint8_t st = 0xff;
        pmu580_rpc_hdr_init((pmu580_rpc_hdr *)rpc, PMU580_UNIT_CLK, PMU580_CLK_RPC_LOAD, 0x1bu);
        pmu580_clk_load_body_init(rpc + 16, loadFeat[i], loadAct[i]);
        r = pmu580Rpc(1, PMU580_UNIT_CLK, PMU580_CLK_RPC_LOAD, 0x1bu, rpc, sizeof(rpc), true, &st);
        if (st != 0) r = kIOReturnIOError;
    }

    const uint32_t lutCfg = rd32(PMU580_NAFLL_GPC_LUT_CFG_REG);
    const uint32_t lutCtl = rd32(PMU580_NAFLL_GPC_LUT_CTL_REG);
    out[1] = lutCfg; out[2] = lutCtl;
    if (r != kIOReturnSuccess || lutCfg != PMU580_NAFLL_GPC_LUT_CFG_EXPECT || !(lutCtl & PMU580_NAFLL_GPC_LUT_EN_BIT)) {
        setProperty("PS-pmu580-nafll", "lut-verify-failed");
        (void)pmu580RestorePreOs();
        return r ? r : kIOReturnIOError;
    }
    pmu580ReadTelemetry();
    setProperty("PS-pmu580-nafll", "ready");
    out[0] = 1;
    PSLOG("PMU580: NAFLL ready (lut_cfg=0x%08x lut_ctl=0x%08x)", lutCfg, lutCtl);
    return kIOReturnSuccess;
}

// ============================================================================
// V6.9: GP107 GDDR5 MCLK Telemetry, Shadow-Bank Init, REFMPLL & DRAMPLL Reclock
// ============================================================================
namespace {
constexpr uint32_t kMclkDramPllReg   = 0x132000u;
constexpr uint32_t kMclkDramPllCoeff = 0x132004u;
constexpr uint32_t kMclkRefPllReg    = 0x132020u;
constexpr uint32_t kMclkRefPllCoeff  = 0x132024u;
constexpr uint32_t kMclkRefPllCfg2   = 0x132028u;
constexpr uint32_t kMclkRefPllCfg3   = 0x13202cu;
constexpr uint32_t kMclkRefPllSsd0   = 0x132030u;
constexpr uint32_t kMclkRefPllSsd1   = 0x132034u;
constexpr uint32_t kMclkFbpaCntrCfg  = 0x132128u;
constexpr uint32_t kMclkFbpaCntrCnt  = 0x13212cu;
constexpr uint32_t kMclkTrimDiv      = 0x137270u;
constexpr uint32_t kMclkTrimAlt      = 0x137300u;
constexpr uint32_t kMclkTrimPllLock  = 0x137390u;
constexpr uint32_t kMclkTrimEc       = 0x1373ecu;
constexpr uint32_t kMclkTrimF0       = 0x1373f0u;
constexpr uint32_t kMclkTrimSel      = 0x1373f4u;
constexpr uint32_t kMclkPpwrOutSet   = 0x10a7e0u;
constexpr uint32_t kMclkPpwrOutClr   = 0x10a7e4u;
constexpr uint32_t kMclkPpwrOutStat  = 0x10a7c4u;
constexpr uint32_t kMclkPpwrFbPause  = (1u << 2);
constexpr uint32_t kMclkFbpaStride   = 0x4000u;
constexpr uint32_t kMclkTrainCmdLow  = 0x800a0000u;
constexpr uint32_t kMclkTrainCmdQuse = 0xa40e0000u;
constexpr uint32_t kMclkTrainCmdRd   = 0xa4040000u;
constexpr uint32_t kMclkTrainCmdWr   = 0xa4080000u;
constexpr uint32_t kMclkTrainCmdTrk  = 0x250c0000u;
constexpr uint32_t kMclkTrainCmdStop = 0x000c0000u;
constexpr uint16_t kMclkPatMaskGddr5 = 0x03d3u;

struct Gp100PllLim {
    uint32_t refclk_khz;
    uint32_t min_vco_khz, max_vco_khz;
    uint32_t min_in_khz,  max_in_khz;
    uint8_t  min_m, max_m, min_n, max_n, min_p, max_p;
};

struct Gp100RefmpllPlan {
    uint8_t  m, n, p;
    uint32_t vco_khz, out_khz;
};

struct Gp100DrampllPlan {
    uint8_t  ref_m, ref_n, ref_p;
    int16_t  ref_sdm;
    uint8_t  dram_n, dram_p;
    bool     use_sdm;
    uint32_t ref_out_khz, dram_vco_khz, out_khz;
};

struct Gp100RamVbiosCfg {
    uint32_t tregs[10];
    uint32_t mr0, mr1, mr3, mr5, mr7, mr8;
    uint32_t ec4, t24_2e8, t34_390, t3c_2f8, t3c_508;
    uint16_t rammap_lo, rammap_hi;
    uint8_t  tidx, bank, cmd_bank;
    uint8_t  base_flags1, flags1, flags2, flags7, flags8;
    uint8_t  t2c_3f, t2c_1fc0, t30_07, t30_f8, ec8;
    bool     has_cmd_bank, use_drampll, is_qdr;
};

struct Gp100RamSaved {
    uint32_t r200, r090, r250, r2e8, r2f8;
    uint32_t r604, r60c, r610, r614, r670, r698, r69c;
    uint32_t r800, r808, r824, r82c, r830, r978, rb00, rd40, rec4, rec8, r100778;
    uint32_t drampll_reg, drampll_coeff, trim_div, trim_alt, r1373ec, r1373f0;
    uint32_t coeff, ssd0, ssd1;
    uint32_t mr0, mr1, mr3, mr5, mr7, mr8;
    uint32_t mem_vref_gaddr, mem_vref_bits, mem_vref_high, mem_vref_low;
    bool     has_mem_vref;
};

static bool mclkPlanRefmpll(const Gp100PllLim &lim, uint32_t targetKhz, Gp100RefmpllPlan *plan) {
    if (!lim.refclk_khz || !targetKhz || !lim.min_p || !lim.min_m || lim.min_vco_khz > lim.max_vco_khz)
        return false;
    uint32_t bestErr = 0xffffffffu;
    bool found = false;
    for (uint32_t p = lim.min_p; p <= lim.max_p && p <= 63u; p++) {
        uint64_t wantVco = (uint64_t)targetKhz * p;
        if (wantVco < lim.min_vco_khz || wantVco > lim.max_vco_khz) continue;
        for (uint32_t m = lim.min_m; m <= lim.max_m && m <= 2u; m++) {
            uint32_t upd = lim.refclk_khz / m;
            if (!upd) continue;
            uint32_t n = (uint32_t)((wantVco + upd / 2u) / upd);
            if (n < lim.min_n || n > lim.max_n || n > 255u) continue;
            uint32_t vco = upd * n;
            if (vco < lim.min_vco_khz || vco > lim.max_vco_khz) continue;
            uint32_t actual = vco / p;
            uint32_t err = actual > targetKhz ? (actual - targetKhz) : (targetKhz - actual);
            if (!found || err < bestErr) {
                bestErr = err;
                plan->m = (uint8_t)m;
                plan->n = (uint8_t)n;
                plan->p = (uint8_t)p;
                plan->vco_khz = vco;
                plan->out_khz = actual;
                found = true;
            }
        }
    }
    return found;
}

static bool mclkPlanDrampll(const Gp100PllLim &reflim, const Gp100PllLim &dramlim,
                            uint32_t targetKhz, uint32_t maxKhz, Gp100DrampllPlan *plan) {
    if (!reflim.refclk_khz || !targetKhz || !reflim.min_p || !reflim.min_m ||
        !dramlim.min_p || !dramlim.min_n || dramlim.min_m > 1u || dramlim.max_m < 1u)
        return false;
    uint32_t bestErr = 0xffffffffu, bestM = 0xffffffffu;
    bool found = false;
    for (uint32_t dp = dramlim.min_p; dp <= dramlim.max_p && dp <= 2u; dp++) {
        uint32_t effMax = dramlim.max_vco_khz / dp;
        if (maxKhz && maxKhz < effMax) effMax = maxKhz;
        uint32_t effTarget = targetKhz < effMax ? targetKhz : effMax;
        uint64_t wantVco = (uint64_t)effTarget * dp;
        if (wantVco < dramlim.min_vco_khz || wantVco > dramlim.max_vco_khz) continue;
        for (uint32_t rp = reflim.min_p; rp <= reflim.max_p && rp <= 63u; rp++) {
            for (uint32_t rm = reflim.min_m; rm <= reflim.max_m && rm <= 2u; rm++) {
                uint32_t upd = reflim.refclk_khz / rm;
                if (!upd) continue;
                if (reflim.min_in_khz && upd < reflim.min_in_khz) continue;
                if (reflim.max_in_khz && upd > reflim.max_in_khz) continue;
                for (uint32_t rn = reflim.min_n; rn <= reflim.max_n && rn <= 255u; rn++) {
                    uint64_t rvco = ((uint64_t)reflim.refclk_khz * (2u * rn + 1u)) / (2u * rm);
                    if (rvco < reflim.min_vco_khz || rvco > reflim.max_vco_khz) continue;
                    uint32_t rin = (uint32_t)(rvco / rp);
                    if (!rin || rin < dramlim.min_in_khz || rin > dramlim.max_in_khz) continue;
                    uint32_t dn = (uint32_t)((wantVco + rin / 2u) / rin);
                    if (dn < dramlim.min_n || dn > dramlim.max_n || dn > 255u) continue;
                    uint32_t dvco = rin * dn;
                    uint32_t actual = dvco / dp;
                    int16_t sdm = 0;
                    bool useSdm = false;
                    if (dvco > dramlim.max_vco_khz || (effMax && actual > effMax)) {
                        uint64_t wantRin = wantVco / dn;
                        uint64_t wantRvco = wantRin * rp;
                        uint64_t wantQ13 = (wantRvco * 8192ULL * rm) / reflim.refclk_khz;
                        uint64_t baseQ13 = (uint64_t)(2u * rn + 1u) * 4096ULL;
                        int64_t delta = (int64_t)wantQ13 - (int64_t)baseQ13;
                        if (delta >= -4096 && delta <= 4095 &&
                            wantRvco >= reflim.min_vco_khz && wantRvco <= reflim.max_vco_khz &&
                            wantRin >= dramlim.min_in_khz && wantRin <= dramlim.max_in_khz) {
                            uint64_t sdmRvco = ((uint64_t)reflim.refclk_khz * (uint64_t)((int64_t)baseQ13 + delta)) / (8192ULL * rm);
                            uint32_t sdmRin = (uint32_t)(sdmRvco / rp);
                            uint32_t sdmDvco = sdmRin * dn;
                            uint32_t sdmAct = sdmDvco / dp;
                            if (sdmRvco >= reflim.min_vco_khz && sdmRvco <= reflim.max_vco_khz &&
                                sdmRin >= dramlim.min_in_khz && sdmRin <= dramlim.max_in_khz &&
                                sdmDvco >= dramlim.min_vco_khz && sdmDvco <= dramlim.max_vco_khz &&
                                (!effMax || sdmAct <= effMax)) {
                                rin = sdmRin; dvco = sdmDvco; actual = sdmAct;
                                sdm = (int16_t)delta; useSdm = true;
                            }
                        }
                        if (!useSdm) {
                            if (dn <= dramlim.min_n) continue;
                            dn--;
                            dvco = rin * dn;
                            if (dvco < dramlim.min_vco_khz || dvco > dramlim.max_vco_khz) continue;
                            actual = dvco / dp;
                            if (effMax && actual > effMax) continue;
                        }
                    }
                    if (dvco < dramlim.min_vco_khz || dvco > dramlim.max_vco_khz) continue;
                    uint32_t err = actual > targetKhz ? (actual - targetKhz) : (targetKhz - actual);
                    if (!found || rm < bestM || (rm == bestM && err < bestErr)) {
                        bestM = rm; bestErr = err;
                        plan->ref_m = (uint8_t)rm; plan->ref_n = (uint8_t)rn; plan->ref_p = (uint8_t)rp;
                        plan->ref_sdm = sdm; plan->use_sdm = useSdm;
                        plan->dram_n = (uint8_t)dn; plan->dram_p = (uint8_t)dp;
                        plan->ref_out_khz = rin; plan->dram_vco_khz = dvco; plan->out_khz = actual;
                        found = true;
                    }
                }
            }
        }
    }
    return found;
}
} // namespace

uint32_t PascalGPU::mclkMeasureMhz() {
    uint32_t save = rd32(kMclkFbpaCntrCfg);
    if (save == 0xffffffffu) return 0;
    wr32(kMclkFbpaCntrCfg, (1u << 24));
    uint32_t cnt = 1u;
    for (int i = 0; i < 20; i++) {
        IODelay(10);
        cnt = rd32(kMclkFbpaCntrCnt);
        if (!cnt || cnt == 0xffffffffu) break;
    }
    uint32_t mhz = 0;
    if (cnt == 0u) {
        wr32(kMclkFbpaCntrCfg, (1u << 20) | (1u << 16) | 2700u | 0x30000000u);
        IODelay(250);
        cnt = rd32(kMclkFbpaCntrCnt);
        if (cnt != 0xffffffffu)
            mhz = ((cnt & 0x000fffffu) * 40u) / 1000u;
    }
    wr32(kMclkFbpaCntrCfg, (1u << 24));
    wr32(kMclkFbpaCntrCfg, save);
    return mhz;
}

uint32_t PascalGPU::mclkActiveFbpaMask() {
    uint32_t fbps  = rd32(0x022438u);
    uint32_t fbpas = rd32(0x022458u);
    uint32_t fbpo  = rd32(0x021d38u);
    uint32_t fbpao = rd32(0x021c14u);
    if (!fbps || !fbpas || fbps > 16u || fbpas > 16u || fbps > 16u / fbpas) return 0;
    if (fbpo == 0xffffffffu || fbpao == 0xffffffffu) return 0;
    uint32_t mask = 0;
    for (uint32_t fbp = 0; fbp < fbps; fbp++) {
        if (fbpo & (1u << fbp)) continue;
        for (uint32_t k = 0; k < fbpas; k++) {
            uint32_t fbpa = fbp * fbpas + k;
            if (!(fbpao & (1u << fbpa))) mask |= (1u << fbpa);
        }
    }
    return mask;
}

uint8_t PascalGPU::mclkRamcfgIndex() {
    uint8_t raw = (uint8_t)((rd32(0x101000u) & 0x0000003cu) >> 2);
    uint8_t mver = 0; uint16_t msz = 0, mptr = 0;
    if (findBitToken('M', &mver, &msz, &mptr) && mver == 2u && msz >= 3u) {
        uint16_t tbl = rom16(mptr + 1u);
        if (tbl && (uint32_t)tbl + raw < romLen())
            return rom8((uint32_t)tbl + raw);
    }
    return raw;
}

bool PascalGPU::mclkRunInitScript(uint32_t off, uint8_t strap, uint8_t groupCnt) {
    if (!off || off >= romLen() || !groupCnt || strap >= groupCnt) return false;
    uint8_t iver = 0; uint16_t isz = 0, iptr = 0;
    uint32_t condTbl = 0;
    if (findBitToken('I', &iver, &isz, &iptr) && isz >= 8u)
        condTbl = rom16(iptr + 6u);

    uint32_t pc = off;
    bool exec = true;
    for (uint32_t step = 0; step < 256u && pc < romLen(); step++) {
        uint8_t op = rom8(pc);
        if (op == 0x71u) return true; // INIT_DONE
        if (op == 0x72u) { exec = true; pc += 1u; continue; } // INIT_RESUME
        if (op == 0x75u) { // INIT_CONDITION
            if (pc + 2u > romLen()) return false;
            uint8_t cid = rom8(pc + 1u);
            pc += 2u;
            if (exec && condTbl && condTbl + (uint32_t)cid * 12u + 12u <= romLen()) {
                uint32_t ce = condTbl + (uint32_t)cid * 12u;
                uint32_t reg = rom32(ce), msk = rom32(ce + 4u), cmp = rom32(ce + 8u);
                if ((rd32(reg) & msk) != cmp) exec = false;
            }
            continue;
        }
        if (op == 0x8fu) { // INIT_RAM_RESTRICT_ZM_REG_GROUP
            if (pc + 7u > romLen()) return false;
            uint32_t reg = rom32(pc + 1u);
            uint8_t incr = rom8(pc + 5u), cnt = rom8(pc + 6u);
            uint32_t nextPc = pc + 7u + 4u * (uint32_t)cnt * (uint32_t)groupCnt;
            if (nextPc > romLen()) return false;
            if (exec) {
                for (uint32_t i = 0; i < cnt; i++) {
                    uint32_t v = rom32(pc + 7u + (i * groupCnt + strap) * 4u);
                    wr32(reg + i * incr, v);
                }
            }
            pc = nextPc;
            continue;
        }
        if (op == 0x7au) { // INIT_NV_REG
            if (pc + 13u > romLen()) return false;
            if (exec) {
                uint32_t reg = rom32(pc + 1u), msk = rom32(pc + 5u), data = rom32(pc + 9u);
                wr32(reg, (rd32(reg) & msk) | data);
            }
            pc += 13u;
            continue;
        }
        if (op == 0x7fu) { // INIT_ZM_REG
            if (pc + 9u > romLen()) return false;
            if (exec) wr32(rom32(pc + 1u), rom32(pc + 5u));
            pc += 9u;
            continue;
        }
        PSLOG("MCLK: init script @0x%x unsupported opcode 0x%02x at 0x%x", off, op, pc);
        return false;
    }
    return false;
}

bool PascalGPU::mclkInitShadowBanks(uint8_t strap) {
    if (fMclkBanksInited) return true;
    uint8_t pver = 0, mver = 0; uint16_t psz = 0, pptr = 0, msz = 0, mptr = 0;
    if (!findBitToken('P', &pver, &psz, &pptr) || pver != 2u || psz < 8u) return false;
    if (!findBitToken('M', &mver, &msz, &mptr) || mver != 2u || msz < 3u) return false;
    uint8_t groupCnt = rom8(mptr);
    uint32_t rbase = rom32(pptr + 4u);
    if (!groupCnt || !rbase || rbase + 0x15u > romLen()) return false;
    uint8_t rver = rom8(rbase), rhdr = rom8(rbase + 1u);
    if (rver != 0x11u || rhdr < 0x15u) return false;

    auto mask32 = [&](uint32_t reg, uint32_t m, uint32_t v) {
        wr32(reg, (rd32(reg) & ~m) | (v & m));
    };

    uint32_t scriptsPtr = rom32(rbase + 0x10u);
    uint8_t  scriptsCnt = rom8(rbase + 0x14u);
    if (scriptsCnt && scriptsCnt <= 16u && scriptsPtr + (uint32_t)scriptsCnt * 4u <= romLen()) {
        uint32_t save = rd32(0x9a065cu) & 0x000000f0u;
        for (uint8_t i = 0; i < scriptsCnt; i++) {
            if (i != (save >> 4)) {
                mask32(0x9a065cu, 0x000000f0u, (uint32_t)i << 4);
                uint32_t scOff = rom32(scriptsPtr + (uint32_t)i * 4u);
                if (!mclkRunInitScript(scOff, strap, groupCnt)) {
                    mask32(0x9a065cu, 0x000000f0u, save);
                    return false;
                }
            }
        }
        mask32(0x9a065cu, 0x000000f0u, save);
    }

    if (rhdr >= 0x1au) {
        uint32_t cmdPtr = rom32(rbase + 0x15u);
        uint8_t  cmdCnt = rom8(rbase + 0x19u);
        if (cmdCnt && cmdCnt <= 16u && cmdPtr && cmdPtr + (uint32_t)cmdCnt * 4u <= romLen()) {
            uint32_t save = rd32(0x9a08e0u) & 0x000000f0u;
            for (uint8_t i = 0; i < cmdCnt; i++) {
                if (i != (save >> 4)) {
                    mask32(0x9a08e0u, 0x000000f0u, (uint32_t)i << 4);
                    uint32_t cmdOff = rom32(cmdPtr + (uint32_t)i * 4u);
                    if (!mclkRunInitScript(cmdOff, strap, groupCnt)) {
                        mask32(0x9a08e0u, 0x000000f0u, save);
                        return false;
                    }
                }
            }
            mask32(0x9a08e0u, 0x000000f0u, save);
        }
    }

    // Matches gp100_ram_init() post-bank setup
    mask32(0x9a0584u, 0x11000000u, 0x00000000u);
    wr32(0x10ecc0u, 0xffffffffu);
    mask32(0x9a0160u, 0x00000010u, 0x00000010u);

    fMclkBanksInited = true;
    PSLOG("MCLK: initialized VBIOS FBIO shadow banks (scripts=%u) for strap=%u", scriptsCnt, strap);
    return true;
}

bool PascalGPU::mclkLoadPatram(uint8_t strap) {
    if (fMclkPatramLoaded) return true;
    uint8_t mver = 0; uint16_t msz = 0, mptr = 0;
    if (!findBitToken('M', &mver, &msz, &mptr) || mver != 2u || msz < 13u) return false;
    uint32_t m0205 = rom32(mptr + 5u);
    uint32_t m0209 = rom32(mptr + 9u);
    if (!m0205 || !m0209 || m0205 + 6u > romLen() || m0209 + 5u > romLen()) return false;
    if (rom8(m0205) != 0x10u || rom8(m0209) != 0x10u) return false;

    uint8_t h5 = rom8(m0205 + 1u), l5 = rom8(m0205 + 2u), ssz5 = rom8(m0205 + 3u), snr5 = rom8(m0205 + 4u), c5 = rom8(m0205 + 5u);
    uint8_t h9 = rom8(m0209 + 1u), l9 = rom8(m0209 + 2u), ssz9 = rom8(m0209 + 3u), c9 = rom8(m0209 + 4u);
    if (strap >= snr5 || !c5 || !c9) return false;

    auto readM0209S = [&](uint8_t idx, uint32_t outData[256], uint8_t *outV02, uint8_t *outV03) -> bool {
        if (idx >= c9) return false;
        uint32_t e = m0209 + h9 + (uint32_t)idx * ((uint32_t)l9 + ssz9);
        if (e + l9 + ssz9 > romLen()) return false;
        uint8_t bits = rom8(e) & 0x3fu;
        uint8_t mod  = rom8(e + 1u);
        *outV02 = rom8(e + 2u) & 0x07u;
        *outV03 = rom8(e + 3u);
        if (!mod || !bits || bits > 32u) return false;
        uint32_t sd = e + l9;
        uint32_t msk = (bits == 32u) ? 0xffffffffu : ((1u << bits) - 1u);
        for (uint32_t i = 0; i < 256u; i++) {
            uint32_t bitPos = (i % mod) * bits;
            uint32_t off = bitPos / 8u;
            uint32_t sh  = bitPos % 8u;
            outData[i] = (rom32(sd + off) >> sh) & msk;
        }
        return true;
    };

    struct PatBuf {
        uint32_t remap[256], t00[256], t01[256], t04[256], t06[256], t07[256], t08[256], t09[256];
    };
    PatBuf *p = (PatBuf *)IOMalloc(sizeof(PatBuf));
    if (!p) return false;
    bzero(p, sizeof(PatBuf));

    uint16_t mask = 0;
    bool ok = true;
    for (uint8_t i = 0; i < c5 && ok; i++) {
        uint32_t e = m0205 + h5 + (uint32_t)i * ((uint32_t)l5 + (uint32_t)snr5 * ssz5);
        if (e + l5 + (uint32_t)snr5 * ssz5 > romLen()) { ok = false; break; }
        uint8_t type = rom8(e);
        uint32_t *dst = nullptr;
        switch (type) {
            case 0x00u: dst = p->t00; break; case 0x01u: dst = p->t01; break;
            case 0x04u: dst = p->t04; break; case 0x06u: dst = p->t06; break;
            case 0x07u: dst = p->t07; break; case 0x08u: dst = p->t08; break;
            case 0x09u: dst = p->t09; break;
            default: continue;
        }
        uint8_t idx = rom8(e + l5 + (uint32_t)strap * ssz5);
        uint8_t v02 = 0, v03 = 0;
        if (!readM0209S(idx, dst, &v02, &v03)) { ok = false; break; }
        if (v02 == 2u) {
            uint8_t rv02 = 0, rv03 = 0;
            if (!readM0209S(v03, p->remap, &rv02, &rv03)) { ok = false; break; }
            for (uint32_t k = 0; k < 256u; k++) {
                if (dst[k] >= 256u) { ok = false; break; }
                dst[k] = p->remap[dst[k]];
            }
        } else if (v02 != 1u) {
            ok = false; break;
        }
        mask |= (uint16_t)(1u << type);
    }

    if (ok && (mask & kMclkPatMaskGddr5) == kMclkPatMaskGddr5) {
        for (uint32_t i = 0; i < 0x30u; i++) {
            for (uint32_t j = 0; j < 8u; j += 4u) {
                wr32(0x9a0968u + j, i << 8);
                wr32(0x9a0920u + j, (p->t08[i] << 4) | p->t06[i]);
                wr32(0x9a0918u + j, p->t00[i]);
                wr32(0x9a0920u + j, 0x00000100u | (p->t09[i] << 4) | p->t07[i]);
                wr32(0x9a0918u + j, p->t01[i]);
            }
        }
        for (uint32_t j = 0; j < 8u; j += 4u) {
            for (uint32_t i = 0; i < 0x100u; i++) {
                wr32(0x9a0968u + j, i);
                wr32(0x9a0900u + j, p->t04[i]);
            }
        }
        fMclkPatramLoaded = true;
        PSLOG("MCLK: loaded GDDR5 VBIOS PATRAM (mask=0x%04x strap=%u)", mask, strap);
    } else {
        ok = false;
    }

    IOFree(p, sizeof(PatBuf));
    return ok;
}

IOReturn PascalGPU::pmu580MclkControl(uint32_t targetMhz, uint64_t out[4]) {
    auto mask32 = [&](uint32_t reg, uint32_t m, uint32_t v) {
        wr32(reg, (rd32(reg) & ~m) | (v & m));
    };
    auto pollMask = [&](uint32_t reg, uint32_t m, uint32_t val, uint32_t timeoutUs) -> bool {
        for (uint32_t t = 0; t < timeoutUs; t += 5u) {
            uint32_t v = rd32(reg);
            if (v == 0xffffffffu) return false;
            if ((v & m) == val) return true;
            IODelay(5);
        }
        uint32_t v = rd32(reg);
        return v != 0xffffffffu && (v & m) == val;
    };
    auto parsePllLim = [&](uint32_t wantReg, Gp100PllLim *lim) -> bool {
        bzero(lim, sizeof(*lim));
        uint8_t cver = 0; uint16_t csz = 0, cptr = 0;
        if (!findBitToken('C', &cver, &csz, &cptr) || cver != 2u || csz < 4u) return false;
        uint32_t ptbl = rom32(cptr + 0u);
        if (!ptbl || ptbl + 5u > romLen() || rom8(ptbl) != 0x40u) return false;
        uint8_t phdr = rom8(ptbl + 1u), pelen = rom8(ptbl + 2u), pcnt = rom8(ptbl + 3u);
        if (pelen < 11u) return false;
        for (uint8_t i = 0; i < pcnt; i++) {
            uint32_t pe = ptbl + phdr + (uint32_t)i * pelen;
            if (pe + pelen > romLen()) break;
            if (rom32(pe + 3u) != wantReg) continue;
            uint32_t d = rom16(pe + 1u);
            if (!d || d + 14u > romLen()) return false;
            lim->min_vco_khz = (uint32_t)rom16(d + 0u) * 1000u;
            lim->max_vco_khz = (uint32_t)rom16(d + 2u) * 1000u;
            lim->min_in_khz  = (uint32_t)rom16(d + 4u) * 1000u;
            lim->max_in_khz  = (uint32_t)rom16(d + 6u) * 1000u;
            lim->min_m = rom8(d + 8u);  lim->max_m = rom8(d + 9u);
            lim->min_n = rom8(d + 10u); lim->max_n = rom8(d + 11u);
            lim->min_p = rom8(d + 12u); lim->max_p = rom8(d + 13u);
            lim->refclk_khz = (wantReg == kMclkRefPllReg) ? 27000u : ((uint32_t)rom16(pe + 7u) * 1000u);
            return true;
        }
        return false;
    };
    auto parseVbiosTiming = [&](uint32_t mhz, uint8_t strap,
                                uint32_t curMr0, uint32_t curMr1, uint32_t curMr3,
                                uint32_t curMr5, uint32_t curMr7, uint32_t curMr8,
                                Gp100RamVbiosCfg *cfg) -> bool {
        bzero(cfg, sizeof(*cfg));
        uint8_t pver = 0; uint16_t psz = 0, pptr = 0;
        if (!findBitToken('P', &pver, &psz, &pptr) || pver != 2u || psz < 12u) return false;
        uint32_t rbase = rom32(pptr + 4u);
        uint32_t tbase = rom32(pptr + 8u);
        if (!rbase || !tbase || rbase + 0x15u > romLen() || tbase + 6u > romLen()) return false;
        uint8_t rver = rom8(rbase), rhdr = rom8(rbase + 1u), rlen = rom8(rbase + 2u);
        uint8_t rssz = rom8(rbase + 3u), rsnr = rom8(rbase + 4u), rcnt = rom8(rbase + 5u);
        if (rver != 0x11u || rhdr < 0x15u || !rcnt || !rsnr || strap >= rsnr) return false;
        uint32_t stride = (uint32_t)rlen + (uint32_t)rsnr * rssz;
        if (rbase + rhdr + (uint32_t)rcnt * stride > romLen()) return false;

        uint32_t scriptsPtr = rom32(rbase + 0x10u);
        uint8_t  scriptsCnt = rom8(rbase + 0x14u);
        uint32_t cmdPtr = (rhdr >= 0x1au) ? rom32(rbase + 0x15u) : 0u;
        uint8_t  cmdCnt = (rhdr >= 0x1au) ? rom8(rbase + 0x19u) : 0u;

        uint8_t tidx = 0xffu;
        uint32_t scriptOff = 0;
        for (uint8_t i = 0; i < rcnt; i++) {
            uint32_t e = rbase + rhdr + (uint32_t)i * stride;
            uint16_t lo = rom16(e + 0u), hi = rom16(e + 2u);
            if (hi && mhz >= lo && mhz <= hi) {
                uint32_t se = e + rlen + (uint32_t)strap * rssz;
                cfg->rammap_lo = lo; cfg->rammap_hi = hi;
                scriptOff = rom32(e + 4u);
                if (rlen > 0x11u) cfg->base_flags1 = rom8(e + 0x11u);
                if (rlen > 0x13u) cfg->cmd_bank = rom8(e + 0x13u) & 3u;
                tidx = rom8(se + 0u);
                if (rssz > 1u) cfg->flags1 = rom8(se + 1u);
                if (rssz > 2u) cfg->flags2 = rom8(se + 2u);
                if (rssz > 7u) cfg->flags7 = rom8(se + 7u);
                if (rssz > 8u) cfg->flags8 = rom8(se + 8u);
                break;
            }
        }
        if (tidx == 0xffu) return false;
        cfg->is_qdr = (cfg->base_flags1 & 0x80u) != 0;
        cfg->use_drampll = (cfg->flags7 & 0x08u) != 0;
        if (cmdCnt && cmdCnt <= 16u && cmdPtr && rlen > 0x13u && cfg->cmd_bank < cmdCnt)
            cfg->has_cmd_bank = true;

        bool bankFound = false;
        if (scriptsCnt && scriptsPtr + (uint32_t)scriptsCnt * 4u <= romLen()) {
            for (uint8_t i = 0; i < scriptsCnt; i++) {
                if (rom32(scriptsPtr + (uint32_t)i * 4u) == scriptOff) {
                    cfg->bank = i; bankFound = true; break;
                }
            }
        }
        if (!bankFound || cfg->bank >= 16u) return false;

        uint8_t tver = rom8(tbase), thdr = rom8(tbase + 1u), telen = rom8(tbase + 2u);
        uint8_t tcnt = rom8(tbase + 5u);
        if (!tcnt) tcnt = rom8(tbase + 3u);
        if (tver != 0x20u || telen < 0x33u || tidx >= tcnt) return false;
        uint32_t te = tbase + thdr + (uint32_t)tidx * telen;
        if (te + telen > romLen()) return false;

        for (uint32_t k = 0; k < 9u; k++) cfg->tregs[k] = rom32(te + k * 4u);
        cfg->tregs[9] = rom32(te + 0x28u);
        cfg->t24_2e8  = rom32(te + 0x24u);
        uint16_t t2c = rom16(te + 0x2cu);
        uint8_t  t2e = rom8(te + 0x2eu), t2f = rom8(te + 0x2fu), t30 = rom8(te + 0x30u);
        uint16_t t31 = rom16(te + 0x31u);
        cfg->t2c_3f = (uint8_t)(t2c & 0x3fu);
        cfg->t2c_1fc0 = (uint8_t)((t2c & 0x1fc0u) >> 6);
        cfg->t30_07 = (uint8_t)(t30 & 0x07u);
        cfg->t30_f8 = (uint8_t)((t30 & 0xf8u) >> 3);
        cfg->ec4 = ((((uint32_t)t31 >> 11) & 1u) << 26) | ((((uint32_t)t31 >> 7) & 0xfu) << 17) |
                   ((((uint32_t)t31 >> 3) & 0xfu) << 8) | ((uint32_t)t31 & 7u);
        cfg->ec8 = (uint8_t)((((t31 >> 15) & 1u) << 5) | ((t31 >> 12) & 7u));
        if (telen >= 0x38u) cfg->t34_390 = rom32(te + 0x34u);
        if (telen >= 0x40u) {
            uint32_t raw3c = rom32(te + 0x3cu);
            cfg->t3c_2f8 = ((raw3c & 0x000000ffu) << 24) | ((raw3c & 0x0000ff00u) << 8) |
                           ((raw3c & 0x00ff0000u) >> 8)  | ((raw3c & 0xff000000u) >> 24);
            cfg->t3c_508 = raw3c;
        }
        cfg->tidx = tidx;

        int wl = (int)((cfg->tregs[1] & 0x00000f80u) >> 7);
        int cl = (int)(cfg->tregs[1] & 0x0000001fu);
        int wr = (int)((cfg->tregs[2] & 0x007f0000u) >> 16);
        if (wl < 1 || wl > 7 || cl < 5 || cl > 36 || wr < 4 || wr > 35) return false;
        cl -= 5; wr -= 4;
        uint32_t at0 = (t2e & 0xc0u) >> 6, at1 = (t2e & 0x30u) >> 4, dt = t2e & 3u, ds = t2f & 3u;
        uint32_t xd = !((cfg->flags1 >> 5) & 1u), vh = (cfg->flags2 >> 4) & 1u, lf = (cfg->flags1 >> 6) & 1u;
        cfg->mr0 = (curMr0 & ~0x00000f7fu) | (((uint32_t)wr & 0xfu) << 8) | (((uint32_t)cl & 0xfu) << 3) | ((uint32_t)wl & 7u);
        cfg->mr1 = (curMr1 & ~0x000000bfu) | ((xd & 1u) << 7) | (((cfg->is_qdr ? at1 : at0) & 3u) << 4) | ((dt & 3u) << 2) | (ds & 3u);
        cfg->mr3 = curMr3; cfg->mr5 = curMr5;
        cfg->mr7 = (curMr7 & ~0x00000088u) | ((vh & 1u) << 7) | ((lf & 1u) << 3);
        cfg->mr8 = (curMr8 & ~0x00000003u) | (((uint32_t)wr & 0x10u) >> 3) | (((uint32_t)cl & 0x10u) >> 4);
        return true;
    };

    const uint32_t mclkBefore = mclkMeasureMhz();
    const uint32_t fbpaMask = mclkActiveFbpaMask();
    const uint8_t  strap = mclkRamcfgIndex();
    const uint32_t mr0 = rd32(0x9a0300u), mr1 = rd32(0x9a0330u), mr3 = rd32(0x9a0338u);
    const uint32_t mr5 = rd32(0x9a0340u), mr7 = rd32(0x9a0348u), mr8 = rd32(0x9a0354u);

    Gp100PllLim refLim, dramLim;
    Gp100RamVbiosCfg bootCfg;
    const bool hasRefLim  = parsePllLim(kMclkRefPllReg, &refLim);
    const bool hasDramLim = parsePllLim(kMclkDramPllReg, &dramLim);
    const bool hasBootCfg = mclkBefore && parseVbiosTiming(mclkBefore, strap, mr0, mr1, mr3, mr5, mr7, mr8, &bootCfg);

    if (targetMhz == 0u) {
        Gp100RamVbiosCfg p5Cfg, p3Cfg, p33Cfg, p0Cfg;
        Gp100RefmpllPlan p5Plan;
        Gp100DrampllPlan p3Plan, p33Plan;
        const bool okP5  = parseVbiosTiming(810u, strap, mr0, mr1, mr3, mr5, mr7, mr8, &p5Cfg) && hasRefLim && mclkPlanRefmpll(refLim, 810000u, &p5Plan);
        const bool okP3  = parseVbiosTiming(2505u, strap, mr0, mr1, mr3, mr5, mr7, mr8, &p3Cfg) && hasRefLim && hasDramLim && mclkPlanDrampll(refLim, dramLim, 2505000u, 2800000u, &p3Plan);
        const bool okP33 = parseVbiosTiming(3300u, strap, mr0, mr1, mr3, mr5, mr7, mr8, &p33Cfg) && hasRefLim && hasDramLim && mclkPlanDrampll(refLim, dramLim, 3300000u, 3300000u, &p33Plan);
        const bool okP0  = parseVbiosTiming(3504u, strap, mr0, mr1, mr3, mr5, mr7, mr8, &p0Cfg);
        char pbuf[320];
        snprintf(pbuf, sizeof(pbuf),
                 "mclk=%uMHz strap=%u fbpa=0x%x boot_fbv=%u p5=%uMHz(fbv=%u) p3=%uMHz(fbv=%u) p33=%uMHz(fbv=%u) p0_fbv=%u",
                 mclkBefore, strap, fbpaMask, hasBootCfg ? ((bootCfg.flags2 >> 2) & 1u) : 9u,
                 okP5 ? (p5Plan.out_khz / 1000u) : 0u, okP5 ? ((p5Cfg.flags2 >> 2) & 1u) : 9u,
                 okP3 ? (p3Plan.out_khz / 1000u) : 0u, okP3 ? ((p3Cfg.flags2 >> 2) & 1u) : 9u,
                 okP33 ? (p33Plan.out_khz / 1000u) : 0u, okP33 ? ((p33Cfg.flags2 >> 2) & 1u) : 9u,
                 okP0 ? ((p0Cfg.flags2 >> 2) & 1u) : 9u);
        setProperty("PS-mclk-probe", pbuf);
        setProperty("PS-mclk-mhz", mclkBefore, 32);
        PSLOG("MCLK probe: %s", pbuf);
        out[0] = mclkBefore;
        out[1] = ((uint64_t)strap << 16) | fbpaMask;
        out[2] = mr0;
        out[3] = mr8;
        return kIOReturnSuccess;
    }

    // Stage 2A + 2B safety gate: non-QDR, same FBVDDQ as boot state
    if (!mclkBefore || !fbpaMask || !hasRefLim || !hasBootCfg)
        return kIOReturnUnsupported;
    if (targetMhz < 300u || targetMhz > 3600u)
        return kIOReturnBadArgument;

    const Gp100RamVbiosCfg &refBootCfg = fMclkBootCfg ? *(const Gp100RamVbiosCfg *)fMclkBootCfg : bootCfg;
    Gp100RamVbiosCfg cfg;
    Gp100RefmpllPlan rplan;
    Gp100DrampllPlan dplan;
    bzero(&rplan, sizeof(rplan));
    bzero(&dplan, sizeof(dplan));
    if (!parseVbiosTiming(targetMhz, strap, mr0, mr1, mr3, mr5, mr7, mr8, &cfg))
        return kIOReturnBadArgument;
    if (cfg.is_qdr || ((cfg.flags2 & 0x04u) != (refBootCfg.flags2 & 0x04u)))
        return kIOReturnUnsupported;

    // V6.11 desktop safety lock: never FB_PAUSE while apps/WindowServer hold active GPU clients!
    if (fClientOpen > 1) {
        setProperty("PS-mclk-last", "refuse-clients-active");
        return kIOReturnBusy;
    }

    // V6.10 anti-crash guard: never switch DRAMPLL -> DRAMPLL directly!
    if (fMclkInDrampll && cfg.use_drampll) {
        uint32_t diff = mclkBefore > targetMhz ? (mclkBefore - targetMhz) : (targetMhz - mclkBefore);
        if (diff <= 40u) {
            out[0] = 1u; out[1] = mclkBefore; out[2] = mclkBefore; out[3] = 0x13u;
            return kIOReturnSuccess;
        }
        setProperty("PS-mclk-last", "refuse-dram-to-dram");
        return kIOReturnBusy;
    }

    if (cfg.use_drampll) {
        if (!hasDramLim || !mclkPlanDrampll(refLim, dramLim, targetMhz * 1000u, (uint32_t)cfg.rammap_hi * 1000u, &dplan))
            return kIOReturnBadArgument;
    } else {
        if (!mclkPlanRefmpll(refLim, targetMhz * 1000u, &rplan))
            return kIOReturnBadArgument;
    }

    // Initialize VBIOS FBIO shadow banks & cmd banks (once) before any bank switch!
    if (!mclkInitShadowBanks(strap)) {
        setProperty("PS-mclk-last", "shadow-bank-init-failed");
        return kIOReturnIOError;
    }
    if (cfg.use_drampll && !mclkLoadPatram(strap)) {
        setProperty("PS-mclk-last", "patram-load-failed");
        return kIOReturnIOError;
    }

    // Capture pristine boot REFMPLL snapshot ONCE before any DRAMPLL switch
    if (!fMclkBootSaved) {
        if (bootCfg.use_drampll) return kIOReturnUnsupported;
        auto *bs = (Gp100RamSaved *)IOMalloc(sizeof(Gp100RamSaved));
        auto *bc = (Gp100RamVbiosCfg *)IOMalloc(sizeof(Gp100RamVbiosCfg));
        if (!bs || !bc) {
            if (bs) IOFree(bs, sizeof(Gp100RamSaved));
            if (bc) IOFree(bc, sizeof(Gp100RamVbiosCfg));
            return kIOReturnNoMemory;
        }
        bzero(bs, sizeof(*bs));
        bs->mr0 = mr0; bs->mr1 = mr1; bs->mr3 = mr3; bs->mr5 = mr5; bs->mr7 = mr7; bs->mr8 = mr8;
        bs->r200 = rd32(0x9a0200u); bs->r090 = rd32(0x9a0090u); bs->r250 = rd32(0x9a0250u);
        bs->r2e8 = rd32(0x9a02e8u); bs->r2f8 = rd32(0x9a02f8u);
        bs->r604 = rd32(0x9a0604u); bs->r60c = rd32(0x9a060cu); bs->r610 = rd32(0x9a0610u);
        bs->r614 = rd32(0x9a0614u); bs->r670 = rd32(0x9a0670u); bs->r698 = rd32(0x9a0698u); bs->r69c = rd32(0x9a069cu);
        bs->r800 = rd32(0x9a0800u); bs->r808 = rd32(0x9a0808u); bs->r824 = rd32(0x9a0824u);
        bs->r82c = rd32(0x9a082cu); bs->r830 = rd32(0x9a0830u); bs->r978 = rd32(0x9a0978u);
        bs->rb00 = rd32(0x9a0b00u); bs->rd40 = rd32(0x9a0d40u); bs->rec4 = rd32(0x9a0ec4u); bs->rec8 = rd32(0x9a0ec8u);
        bs->r100778 = rd32(0x100778u);
        bs->drampll_reg = rd32(kMclkDramPllReg); bs->drampll_coeff = rd32(kMclkDramPllCoeff);
        bs->trim_div = rd32(kMclkTrimDiv); bs->trim_alt = rd32(kMclkTrimAlt);
        bs->r1373ec = rd32(kMclkTrimEc); bs->r1373f0 = rd32(kMclkTrimF0);
        bs->coeff = rd32(kMclkRefPllCoeff); bs->ssd0 = rd32(kMclkRefPllSsd0); bs->ssd1 = rd32(kMclkRefPllSsd1);
        uint16_t dcb = rom16(0x36u);
        uint16_t gpioPtr = (dcb && (uint32_t)dcb + 0x0cu <= romLen()) ? rom16(dcb + 0x0au) : 0u;
        if (gpioPtr && (uint32_t)gpioPtr + 6u <= romLen() && rom8(gpioPtr) == 0x41u) {
            uint8_t ghdr = rom8(gpioPtr + 1u), gcnt = rom8(gpioPtr + 2u), glen = rom8(gpioPtr + 3u);
            if (glen >= 5u) {
                for (uint8_t i = 0; i < gcnt; i++) {
                    uint32_t ge = (uint32_t)gpioPtr + ghdr + (uint32_t)i * glen;
                    if (ge + glen > romLen()) break;
                    uint32_t v = rom32(ge);
                    uint8_t line = (uint8_t)(v & 0x3fu), func = (uint8_t)((v >> 8) & 0xffu);
                    if (func == 0x2eu && line < 32u) {
                        uint8_t b4 = rom8(ge + 4u);
                        uint32_t log0 = (b4 & 0x30u) >> 4, log1 = (b4 & 0xc0u) >> 6;
                        bs->mem_vref_gaddr = 0x00d610u + (uint32_t)line * 4u;
                        bs->mem_vref_bits  = rd32(bs->mem_vref_gaddr) & 0x00003000u;
                        bs->mem_vref_high  = (log1 ^ 2u) << 12;
                        bs->mem_vref_low   = (log0 ^ 2u) << 12;
                        bs->has_mem_vref   = true;
                        break;
                    }
                }
            }
        }
        *bc = bootCfg;
        fMclkBootSaved = bs;
        fMclkBootCfg = bc;
    }

    // Wait briefly for PGRAPH to be quiet before pausing FB (only if PGRAPH is enabled in PMC_ENABLE)
    bool idle = false;
    uint32_t quietHits = 0;
    for (uint32_t t = 0; t < 2500u; t++) {
        uint32_t pmc = rd32(0x000200u);
        bool grEnabled = (pmc != 0xffffffffu) && ((pmc & 0x00001000u) != 0u);
        bool grIdle = !grEnabled || ((rd32(0x400700u) == 0u) && ((rd32(0x40060cu) & 1u) == 0u));
        if (grIdle) {
            if (++quietHits >= 5u) { idle = true; break; }
        } else {
            quietHits = 0u;
        }
        IODelay(100);
    }
    if (!idle) {
        setProperty("PS-mclk-last", "gpu-busy");
        out[0] = 0; out[1] = mclkBefore; out[2] = rd32(0x400700u); out[3] = rd32(0x40060cu);
        return kIOReturnBusy;
    }

    const Gp100RamSaved &s = *(const Gp100RamSaved *)fMclkBootSaved;
    const Gp100RamVbiosCfg &savedBootCfg = *(const Gp100RamVbiosCfg *)fMclkBootCfg;
    auto writeMemVref = [&](uint32_t gaddr, uint32_t bits) {
        if ((rd32(gaddr) & 0x00003000u) == bits) return;
        mask32(gaddr, 0x00003000u, bits);
        wr32(0x00d604u, 1u);
        IODelay(20);
    };

    auto writeTimings = [&](const Gp100RamVbiosCfg &c) {
        uint32_t t24cHi = (c.tregs[9] & 0x7f000000u) >> 24;
        if (t24cHi < c.t2c_1fc0) t24cHi = c.t2c_1fc0;
        uint32_t t24c = (rd32(0x9a024cu) & ~0x7f000000u) | (t24cHi << 24);
        wr32(0x9a0248u, c.tregs[9]);
        wr32(0x9a0290u, c.tregs[0]); wr32(0x9a0294u, c.tregs[1]); wr32(0x9a0298u, c.tregs[2]);
        wr32(0x9a029cu, c.tregs[3]); wr32(0x9a02a0u, c.tregs[4]); wr32(0x9a02a4u, c.tregs[5]);
        wr32(0x9a02a8u, c.tregs[6]); wr32(0x9a02acu, c.tregs[7]); wr32(0x9a02ccu, c.tregs[8]);
        if (c.t24_2e8) wr32(0x9a02e8u, c.t24_2e8);
        if (c.t3c_2f8) wr32(0x9a02f8u, c.t3c_2f8);
        mask32(0x9a0250u, 0x000003f0u, (uint32_t)c.t2c_3f << 4);
        wr32(0x9a024cu, t24c);
        mask32(0x9a0224u, 0x001f0000u, (uint32_t)c.t30_f8 << 16);
    };
    auto trainPartitions = [&](uint32_t cmd) -> bool {
        bool ok = true;
        for (uint32_t i = 0; i < 16u; i++) {
            if (!(fbpaMask & (1u << i))) continue;
            wr32(0x900910u + i * kMclkFbpaStride, cmd);
            wr32(0x900914u + i * kMclkFbpaStride, cmd);
        }
        for (uint32_t i = 0; i < 16u; i++) {
            if (!(fbpaMask & (1u << i))) continue;
            if (!pollMask(0x900974u + i * kMclkFbpaStride, 0x0fu, 0u, 50000u)) ok = false;
        }
        return ok;
    };
    auto enterSelfRefresh = [&](uint32_t v200Base) {
        uint32_t v200 = v200Base & ~0x00000800u;
        wr32(0x9a0200u, v200);
        wr32(0x9a0210u, 0u);
        IODelay(2);
        wr32(0x9a0310u, 1u);
        IODelay(2);
        wr32(0x9a0200u, v200 | 0x80000000u);
        wr32(0x9a0314u, 1u);
        wr32(0x9a0200u, v200);
        wr32(0x9a0090u, 0x00000061u);
        wr32(0x9a0090u, 0xc000007fu);
        IODelay(5);
    };
    auto switchRefmpll = [&](const Gp100RamVbiosCfg &c, uint32_t targetCoeff,
                             uint32_t targetSsd0, uint32_t targetSsd1,
                             bool fromDrampll, bool drampllActive, bool rollback, bool *pllOk) -> bool {
        const uint32_t base824 = s.r824 & ~0x800b0000u;
        const uint32_t bval = ((uint32_t)c.bank << 4) | c.bank;
        const uint32_t cval = ((uint32_t)c.cmd_bank << 4) | c.cmd_bank;
        wr32(0x9a0698u, 0u); wr32(0x9a069cu, 0u);
        wr32(0x9a0824u, base824 | 0x00030000u);
        wr32(0x9a1f38u, 0x00010000u); wr32(0x9a1f34u, 0x00010000u);
        wr32(0x9a0d34u, 0u);
        wr32(0x9a0824u, base824 | 0x800b0000u);
        wr32(0x9a0824u, base824 | 0x00030000u);
        if (fromDrampll) {
            if (drampllActive) {
                wr32(kMclkTrimSel, 0x00001112u);
                wr32(kMclkTrimSel, 0x00001110u);
                wr32(kMclkTrimSel, 0x00001100u);
            }
            wr32(kMclkDramPllReg, 0x98010000u);
            wr32(kMclkDramPllReg, s.drampll_reg);
            wr32(kMclkTrimAlt, s.trim_alt);
            wr32(0x9a0d40u, s.rd40);
            wr32(0x9a0808u, s.r808);
            wr32(0x9a0200u, s.r200 & ~0x00000800u);
            wr32(0x9a0800u, s.r800);
            wr32(0x9a0830u, s.r830 | 0x01000000u);
            wr32(0x9a0830u, s.r830);
        } else {
            wr32(kMclkTrimSel, 0x00010011u);
            wr32(kMclkTrimSel, 0x00010010u);
            wr32(kMclkTrimSel, 0x00010000u);
        }

        wr32(kMclkRefPllReg,   0x20030000u);
        wr32(0x137320u,        0u);
        wr32(kMclkRefPllSsd0,  targetSsd0);
        wr32(kMclkRefPllSsd1,  targetSsd1);
        wr32(kMclkRefPllCoeff, targetCoeff);
        wr32(kMclkRefPllCfg3,  0x00000100u);
        wr32(kMclkRefPllCfg2,  0x10080010u);
        wr32(kMclkRefPllReg,   0x20030001u);
        *pllOk = pollMask(kMclkTrimPllLock, 0x00020000u, 0x00020000u, 50000u);
        if (!*pllOk) {
            if (fromDrampll && s.has_mem_vref) writeMemVref(s.mem_vref_gaddr, s.mem_vref_bits);
            return false;
        }

        wr32(kMclkRefPllCfg3, 0x00000300u);
        wr32(kMclkRefPllCfg2, 0x10040010u);
        wr32(kMclkTrimSel, 0x00010100u);
        wr32(kMclkTrimSel, 0x00010110u);
        if (fromDrampll) wr32(kMclkTrimF0, s.r1373f0);
        if (rollback)    wr32(kMclkTrimEc, s.r1373ec);
        else             mask32(kMclkTrimEc, 0x00030000u, 0x00010000u);
        wr32(kMclkTrimSel, 0x00010111u);
        wr32(kMclkTrimSel, fromDrampll ? 0x00000011u : 0x00000111u);

        if (fromDrampll && s.has_mem_vref) writeMemVref(s.mem_vref_gaddr, s.mem_vref_bits);

        wr32(0x9a065cu, bval);
        if (c.has_cmd_bank) mask32(0x9a08e0u, 0x000000ffu, cval);
        wr32(0x9a0670u, s.r670 | 0x80000000u);
        wr32(0x9a0698u, rollback ? s.r698 : 0u);
        wr32(0x9a069cu, rollback ? s.r69c : 0u);
        wr32(0x9a0ed4u, 0x40000000u);
        wr32(0x9a0ed4u, 0u);
        wr32(0x9a0824u, base824);
        IODelay(fromDrampll ? 300 : 15);
        wr32(0x9a0670u, s.r670);

        if (fromDrampll) {
            wr32(0x9a082cu, s.r82c);
            wr32(0x9a0614u, s.r614); wr32(0x9a0610u, s.r610); wr32(0x100778u, s.r100778);
            wr32(0x9a0ec8u, s.rec8); wr32(0x9a0ec4u, s.rec4); wr32(0x9a0250u, s.r250);
            wr32(0x9a0604u, s.r604); wr32(0x9a060cu, s.r60c); wr32(0x9a0b00u, s.rb00);
        } else if (rollback) {
            wr32(0x9a0808u, s.r808);
        } else {
            uint32_t d808 = 0;
            if (!(c.flags1 & 0x04u)) d808 |= 0x20200000u;
            if (!(c.flags7 & 0x80u)) d808 |= 0x12800000u;
            mask32(0x9a0808u, 0x33f00000u, d808);
        }
        writeTimings(c);
        if (rollback) {
            wr32(0x9a02e8u, s.r2e8);
            wr32(0x9a02f8u, s.r2f8);
        }

        wr32(0x9a0090u, s.r090);
        IODelay(5);
        wr32(0x9a0314u, 1u);
        wr32(0x9a0310u, 1u);
        wr32(0x9a0210u, 0x80000000u);
        IODelay(2);

        wr32(0x9a0300u, rollback ? s.mr0 : c.mr0);
        wr32(0x9a0354u, rollback ? s.mr8 : c.mr8);
        if (fromDrampll) {
            wr32(0x9a0330u, s.mr1);
            wr32(0x9a0348u, s.mr7);
        }
        IODelay(2);

        wr32(0x9a0200u, (s.r200 & ~0x00000800u) | 0x80000000u);
        wr32(0x9a0318u, 1u);
        wr32(0x9a0200u, s.r200 & ~0x00000800u);
        IODelay(2);

        if (fromDrampll) wr32(0x9a0978u, s.r978);
        wr32(0x9a0830u, s.r830 | 1u);
        bool trainOk = trainPartitions(kMclkTrainCmdLow);
        IODelay(500);
        wr32(0x9a0830u, s.r830 | 0x01000000u);
        wr32(0x9a0830u, s.r830);
        return trainOk;
    };

    auto switchDrampll = [&](const Gp100RamVbiosCfg &c, const Gp100DrampllPlan &pl, bool *pllOk) -> bool {
        const uint32_t refCoeff = ((uint32_t)pl.ref_p << 16) | ((uint32_t)pl.ref_n << 8) | pl.ref_m;
        const uint32_t dramCoeff = (((uint32_t)pl.dram_p - 1u) << 28) | (1u << 16) | ((uint32_t)pl.dram_n << 8) | 1u;
        const uint32_t v200Post = (s.r200 & ~0x00008800u) | 0x18800000u;
        uint32_t v808 = (s.r808 & ~0x33f00000u) | 0x00080000u;
        if (!(c.flags1 & 0x04u)) v808 |= 0x20200000u;
        if (!(c.flags7 & 0x80u)) v808 |= 0x12800000u;
        const uint32_t v830Pre = (s.r830 & ~0x00800001u) | 0x00408010u;
        uint32_t v830Post = v830Pre & ~0x00007000u;
        if (c.flags8 & 0x08u) v830Post |= 0x00002000u;
        if (c.flags8 & 0x04u) v830Post |= 0x00001000u;
        if (c.flags8 & 0x02u) v830Post |= 0x00004000u;
        const uint32_t v824Hold = (s.r824 & ~0x770b0000u) | 0xb7080000u | 0x40000000u;
        const uint32_t bval = ((uint32_t)c.bank << 4) | c.bank;
        const uint32_t cval = ((uint32_t)c.cmd_bank << 4) | c.cmd_bank;
        const uint32_t t30  = c.t30_07 & 7u;

        if (s.has_mem_vref)
            writeMemVref(s.mem_vref_gaddr, !(c.flags2 & 0x08u) ? s.mem_vref_high : s.mem_vref_low);

        wr32(0x9a0698u, 0u); wr32(0x9a069cu, 0u);
        wr32(0x9a0824u, v824Hold);
        mask32(0x9a0d40u, 0x20u, 0x20u);
        mask32(0x9a0800u, 0x04u, 0x00u);
        wr32(kMclkTrimF0, 3u);
        wr32(0x9a0830u, v830Pre);

        wr32(kMclkTrimSel, 0x00010011u);
        wr32(kMclkTrimSel, 0x00010010u);
        wr32(kMclkTrimSel, 0x00010000u);
        wr32(kMclkRefPllReg, 0x20030000u);
        wr32(0x137320u, 0u);
        wr32(kMclkRefPllSsd0, pl.use_sdm ? 2u : 4u);
        wr32(kMclkRefPllSsd1, pl.use_sdm ? ((uint32_t)(uint16_t)pl.ref_sdm << 16) : 0u);
        wr32(kMclkRefPllCoeff, refCoeff);
        wr32(kMclkRefPllCfg3, 0x00000100u);
        wr32(kMclkRefPllCfg2, 0x10080010u);
        wr32(kMclkRefPllReg, 0x20030001u);
        if (!pollMask(kMclkTrimPllLock, 0x00020000u, 0x00020000u, 50000u)) { *pllOk = false; return false; }
        wr32(kMclkRefPllCfg3, 0x00000300u);
        wr32(kMclkRefPllCfg2, 0x10040010u);

        wr32(kMclkTrimSel, 0u);
        wr32(kMclkDramPllReg, 0x98010000u);
        wr32(kMclkDramPllCoeff, dramCoeff);
        wr32(kMclkDramPllReg, 0x98010001u);
        if (!pollMask(kMclkTrimPllLock, 0x00000002u, 0x00000002u, 50000u)) {
            wr32(kMclkDramPllReg, 0x18010000u);
            *pllOk = false; return false;
        }
        *pllOk = true;

        wr32(kMclkTrimSel, 0x00001100u);
        wr32(kMclkTrimSel, 0x00001110u);
        mask32(kMclkTrimEc, 0x00030000u, 0x00030000u);
        wr32(kMclkTrimF0, 2u);
        wr32(kMclkTrimSel, 0x00001112u);
        wr32(kMclkTrimSel, 0x00000012u);

        wr32(0x9a0808u, v808);
        wr32(0x9a0200u, v200Post);
        wr32(0x9a0824u, v824Hold & ~0x00000002u);
        wr32(0x9a0824u, v824Hold & ~0x00000062u);
        wr32(0x9a1f38u, 0x00010000u);
        wr32(0x9a1f34u, 0x00010000u);
        wr32(0x9a0d34u, 0u);
        IODelay(300);

        wr32(0x9a065cu, bval);
        if (c.has_cmd_bank) mask32(0x9a08e0u, 0x000000ffu, cval);
        wr32(0x9a0670u, s.r670 | 0x80000000u);
        wr32(0x9a0ed4u, 0x40000000u);
        wr32(0x9a0ed4u, 0u);
        IODelay(300);
        wr32(0x9a0670u, s.r670);

        mask32(0x9a082cu, 0x00100000u, (c.flags8 & 0x01u) ? 0x00100000u : 0u);
        writeTimings(c);
        mask32(0x9a060cu, 0x80u, (c.flags8 & 0x10u) ? 0x80u : 0u);
        mask32(0x9a0614u, 0x70077000u, (t30 << 28) | (t30 << 16) | (t30 << 12));
        mask32(0x9a0610u, 0x70077000u, (t30 << 28) | (t30 << 16) | (t30 << 12));
        mask32(0x100778u, 0x00000777u, (t30 << 8) | (t30 << 4) | t30);
        mask32(0x9a0ec8u, 0x27u, c.ec8);
        mask32(0x9a0ec4u, 0x041e0f07u, c.ec4);
        mask32(0x9a0250u, 1u, 0u);

        wr32(0x9a0090u, s.r090);
        IODelay(5);
        wr32(0x9a0314u, 1u); wr32(0x9a0310u, 1u); wr32(0x9a0210u, 0x80000000u);
        IODelay(2);

        wr32(0x9a0300u, c.mr0); wr32(0x9a0354u, c.mr8);
        wr32(0x9a0330u, c.mr1); wr32(0x9a0348u, c.mr7);
        IODelay(2);

        wr32(0x9a0200u, v200Post | 0x80000000u);
        wr32(0x9a0318u, 1u);
        wr32(0x9a0200u, v200Post);
        IODelay(2);

        wr32(0x9a0830u, v830Post);
        mask32(0x9a0978u, 0x0004200fu, 0x0004000fu);
        bool quseOk = trainPartitions(kMclkTrainCmdQuse); IODelay(200);
        bool rdOk   = trainPartitions(kMclkTrainCmdRd);   IODelay(200);
        bool wrOk   = trainPartitions(kMclkTrainCmdWr);
        IODelay(500);
        // GP107 GDDR5: WR training is authoritative for 0x900974[3:0] completion; log QUSE/RD for diagnostics
        if (!quseOk || !rdOk)
            PSLOG("MCLK: DRAMPLL train diag quse=%d rd=%d wr=%d", quseOk ? 1 : 0, rdOk ? 1 : 0, wrOk ? 1 : 0);
        bool trainOk = wrOk;

        if (trainOk) {
            for (uint32_t i = 0; i < 16u; i++) {
                if (!(fbpaMask & (1u << i))) continue;
                wr32(0x900910u + i * kMclkFbpaStride, kMclkTrainCmdTrk);
                wr32(0x900914u + i * kMclkFbpaStride, kMclkTrainCmdTrk);
            }
        }
        return trainOk;
    };

    const bool wasInDrampll = fMclkInDrampll;
    if (wasInDrampll) {
        (void)trainPartitions(kMclkTrainCmdStop);
        IODelay(500);
    }
    if (cfg.use_drampll && !wasInDrampll) {
        wr32(kMclkDramPllReg, 0x98010000u);
        (void)rd32(kMclkDramPllReg); (void)rd32(kMclkDramPllReg);
        IODelay(25);
        wr32(kMclkTrimAlt, 0x20000103u);
        (void)rd32(kMclkTrimAlt);
    }

    // Flush FB, pause PFIFO_FB_IFACE, and assert PPWR_FB_PAUSE (matches ramgp100.c)
    wr32(0x070000u, 1u);
    (void)pollMask(0x070000u, 2u, 0u, 20000u);
    const uint32_t pfifoSav = rd32(0x0026f0u);
    wr32(0x0026f0u, pfifoSav & ~1u);
    wr32(kMclkPpwrOutSet, kMclkPpwrFbPause);
    if (!pollMask(kMclkPpwrOutStat, kMclkPpwrFbPause, kMclkPpwrFbPause, 10000u)) {
        wr32(kMclkPpwrOutClr, kMclkPpwrFbPause);
        wr32(0x0026f0u, pfifoSav);
        if (wasInDrampll) {
            for (uint32_t i = 0; i < 16u; i++) {
                if (!(fbpaMask & (1u << i))) continue;
                wr32(0x900910u + i * kMclkFbpaStride, kMclkTrainCmdTrk);
                wr32(0x900914u + i * kMclkFbpaStride, kMclkTrainCmdTrk);
            }
        }
        if (cfg.use_drampll && !wasInDrampll) {
            wr32(kMclkTrimAlt, s.trim_alt);
            wr32(kMclkDramPllReg, s.drampll_reg);
        }
        setProperty("PS-mclk-last", "fb-pause-timeout");
        out[0] = 0; out[1] = mclkBefore; out[2] = mclkBefore; out[3] = 0xdead0001u;
        return kIOReturnTimeout;
    }
    IODelay(50);

    enterSelfRefresh(wasInDrampll ? fMclkHigh200 : s.r200);
    bool pllOk = false, trainOk = false, rbPllOk = false, rbTrainOk = false;
    uint32_t final200 = s.r200;

    if (cfg.use_drampll) {
        trainOk = switchDrampll(cfg, dplan, &pllOk);
        final200 = (s.r200 & ~0x00008800u) | 0x18800000u | (s.r200 & 0x00000800u);
    } else {
        const uint32_t targetCoeff = ((uint32_t)rplan.p << 16) | ((uint32_t)rplan.n << 8) | rplan.m;
        trainOk = switchRefmpll(cfg, targetCoeff, 0x00000004u, 0u, wasInDrampll, wasInDrampll, false, &pllOk);
        final200 = s.r200;
    }

    if (!pllOk || !trainOk) {
        PSLOG("MCLK: %u MHz failed (dram=%d pll=%d train=%d), rolling back to boot REFMPLL",
              targetMhz, cfg.use_drampll ? 1 : 0, pllOk ? 1 : 0, trainOk ? 1 : 0);
        uint32_t rb200 = cfg.use_drampll ? ((s.r200 & ~0x00008800u) | 0x18800000u) : s.r200;
        if (pllOk) enterSelfRefresh(rb200);
        rbTrainOk = switchRefmpll(savedBootCfg, s.coeff, s.ssd0, s.ssd1,
                                  cfg.use_drampll || wasInDrampll,
                                  (cfg.use_drampll && pllOk) || (wasInDrampll && !pllOk),
                                  true, &rbPllOk);
        final200 = s.r200;
        fMclkInDrampll = false;
    } else {
        fMclkInDrampll = cfg.use_drampll;
        if (cfg.use_drampll) fMclkHigh200 = final200;
    }

    wr32(kMclkPpwrOutClr, kMclkPpwrFbPause);
    bool resumed = pollMask(kMclkPpwrOutStat, kMclkPpwrFbPause, 0u, 10000u);
    wr32(0x9a0200u, final200);
    wr32(0x0026f0u, pfifoSav);

    const uint32_t mclkAfter = mclkMeasureMhz();
    char mbuf[160], lbuf[160];
    snprintf(mbuf, sizeof(mbuf), "ref=%08x coef=%08x dram=%08x dcoef=%08x f0=%08x sel=%08x",
             rd32(kMclkRefPllReg), rd32(kMclkRefPllCoeff), rd32(kMclkDramPllReg), rd32(kMclkDramPllCoeff),
             rd32(kMclkTrimF0), rd32(kMclkTrimSel));
    snprintf(lbuf, sizeof(lbuf), "%u->%uMHz target=%u dram=%d ok=%d pll=%d train=%d rb=%d/%d res=%d",
             mclkBefore, mclkAfter, targetMhz, cfg.use_drampll ? 1 : 0,
             (pllOk && trainOk && resumed) ? 1 : 0, pllOk ? 1 : 0, trainOk ? 1 : 0,
             rbPllOk ? 1 : 0, rbTrainOk ? 1 : 0, resumed ? 1 : 0);
    setProperty("PS-mclk-regs", mbuf);
    setProperty("PS-mclk-last", lbuf);
    setProperty("PS-mclk-mhz", mclkAfter, 32);

    out[0] = (pllOk && trainOk && resumed) ? 1u : 0u;
    out[1] = mclkBefore;
    out[2] = mclkAfter;
    out[3] = ((uint64_t)resumed << 4) | ((uint64_t)rbTrainOk << 3) | ((uint64_t)rbPllOk << 2) |
             ((uint64_t)trainOk << 1) | (uint64_t)pllOk;
    PSLOG("MCLK: %s", lbuf);
    return (pllOk && trainOk && resumed) ? kIOReturnSuccess : kIOReturnIOError;
}

void PascalGPU::stop(IOService *provider) {
    PMstop();
    fMmio = nullptr; fBar0Len = 0;
    OSSafeReleaseNULL(fJobMap);
    OSSafeReleaseNULL(fBar1);
    OSSafeReleaseNULL(fBar0);
    OSSafeReleaseNULL(fRom);
    OSSafeReleaseNULL(fPci);
    for (auto &d : fFw) OSSafeReleaseNULL(d);
    OSSafeReleaseNULL(fWpr);
    if (fFlushPage) { fFlushPage->complete(); OSSafeReleaseNULL(fFlushPage); }
    if (fAcrRam) { fAcrRam->complete(); OSSafeReleaseNULL(fAcrRam); }
    if (fCxDma) { fCxDma->clearMemoryDescriptor(); OSSafeReleaseNULL(fCxDma); }
    if (fCxBuf) { fCxBuf->complete(); OSSafeReleaseNULL(fCxBuf); }
    if (fNvBo) { for (uint32_t i = 0; i < kNvBoSlots; i++) nvFreeBo(i); IOFree(fNvBo, kNvBoSlots * sizeof(NvBo)); fNvBo = nullptr; }
    nvDrainQuar();
    if (fNvMap) { IOFree(fNvMap, kNvMapSlots * sizeof(NvMap)); fNvMap = nullptr; }
    if (fMclkBootSaved) { IOFree(fMclkBootSaved, sizeof(Gp100RamSaved)); fMclkBootSaved = nullptr; }
    if (fMclkBootCfg)   { IOFree(fMclkBootCfg,   sizeof(Gp100RamVbiosCfg)); fMclkBootCfg = nullptr; }
    if (fCmdLock) { IOLockFree(fCmdLock); fCmdLock = nullptr; }
    IOService::stop(provider);
}
