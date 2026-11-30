# ginkgo donanım değerleri (canlı device tree'den, 2026-11-30)

Kaynak: `adb shell tar /sys/firmware/devicetree/base` (root gerekmedi) → `dt/ginkgo-live.dts`.
Bu, ABL'nin düzeltmelerinden SONRA çekirdeğe verilen ağaç, yani bellek değerleri gerçek.

| Bileşen | Değer | sweet karşılığı |
|---|---|---|
| Kök compatible | `qcom,trinket-idp`, `qcom,trinket`, `qcom,idp` (model "IDP", board-id <0x22 0>) — **`xiaomi,ginkgo` YOK** | `xiaomi,sweet` |
| DRAM | 0x40000000 + 0x3dd00000 (~989 MB), 0x80000000 + 0x40000000 (1 GB), 0xc0000000 + 0x80000000 (2 GB) → 0x40000000–0x140000000 neredeyse sürekli | 0x80000000 + 2 GiB, highmem 0x100000000 |
| GIC | GICv3, GICD 0x0f200000 (0x10000), GICR 0x0f300000 (0x100000) — tahmin doğrulandı | 0x17a00000 / 0x17a60000 |
| Zamanlayıcı | 19.2 MHz (0x124f800); PPI 1,2,3,0 → INTID 17,18,19,16 → **ptimer 18, vtimer 19** (sweet ile aynı) | aynı |
| Ekran | Aktif panel `dsi_nt36672a_tianma_vid_display`, 1080x2340 (0x438 x 0x924), video mode. cont_splash 0x5c000000, boyut 0xf00000. Tahmini stride 4320 (1080*4) — **piksel formatı/stride doğrulanmadı** | 0x9c000000, 1080x2400 |
| eMMC | `sdhc_1` @ 0x4744000 (hc_mem 0x1000), cmdq 0x4745000, ice 0x4748000; `qcom,sdhci-msm-v5`, 8-bit bus, IRQ SPI 0x15c/0x160 (348/352) | UFS |
| Dokunmatik | **SPI**, QUPv3 SE2 `spi@4a88000`, `qcom,spi-geni`, IRQ SPI 0x149; cihaz CS0, 8 MHz; compatible `focaltech,fts`, `novatek,NVT-ts-spi`. Reset TLMM GPIO 87, irq-gpio TLMM GPIO 88; ancak `interrupts = <13 FALLING>` on TLMM — **GPIO 13 / 88 çelişkisi, doğrula**. Güç: touch_lab / touch_ibb (LCDB, panel ile paylaşımlı), vddio | Goodix I2C 0x5d, SE7 |
| Tuşlar | SPMI arbiter `qcom,spmi@1c40000`; PM6125 (SID 0) PON @ 0x800: KPDPWR → KEY_POWER (0x74), RESIN → KEY_VOLUMEDOWN (0x72). Ses açma: PM6125 GPIO5 (active low), KEY_VOLUMEUP | PON 0x810, PM6150L GPIO2 |
| UART | GENI console 0x4a90000 (fiziksel erişim yok, ekran konsolu kullanılacak) | yok |

Notlar:
- Kök dosya sisteminde `xiaomi,ginkgo` olmadığı için PlatformExpert eşleşmesi `qcom,trinket` üzerinden yapılmalı.
- Bellek tabanı 0x40000000; kernel physBase sweet'teki 0xb0000000 yerine yeni seçilmeli (reserved-memory bölgelerinden kaçınarak).
- Panel çeşitleri farklı olabilir (shenchao / tianma). Bu telefonda tianma aktif.
