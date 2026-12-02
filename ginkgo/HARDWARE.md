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

# Durum ve bulgular (2026-12-02)

Çalışan: 4K sayfalı GINKGO XNU, eMMC'deki iOS 16.7.16 kökünden kilit ekranı ve uygulamalar (~4-5 dk), 8 çekirdek (`cpus=8`), güç/ses tuşları, dokunmatik.

- **CPU:** Kryo 260 (A73/A53, ARMv8.0), 16K granül yok → 4K çekirdek, `-mcpu=cortex-a53`. GICR ISENABLER0'ın ilk yazımı kayboluyor; her çekirdek `ml_set_decrementer`'da kendi redistributor'ını yeniden yazıyor. PSCI CPU_ON ile 2 küme × 4 çekirdek (MPIDR 0x000-0x003, 0x100-0x103).
- **eMMC (sdhc_1 0x4744000):** ABL kapatıyor → tam SDHCI başlatma. PIO ~5,5 MB/s; `emmcdma=1` ADMA2 okuma (açılışta PIO ile karşılaştırılır), `emmchs=1` HS 52 MHz, `emmcbench=1` ölçüm. Yazma yalnızca `emmcrw=1` ile ve bölüm sınırı kontrolüyle.
- **Tuşlar:** PMIC arbiter v5 (0x1c40000/0x3e00000/0x1c0a000), PM6125 PON + GPIO5 (ses açma), yalnızca okuma.
- **Dokunmatik:** Novatek NT36672A (panel `dsi_nt36672a_tianma_vid_display`), QUP0 SE2 0x4a88000 GENI SPI (FW 0x101, proto 1). Tuzaklar: `SPI_TX_RX` tam çift yönlü değil, önce TX sonra RX (okuma = TX [adr, dummy] + RX n); TX FIFO TX watermark'tan sonra doldurulmalı; abort TX FIFO'yu boşaltmıyor (artıklar CS3'e gönderilir); komuttan sonra `GENI_FORCE_DEFAULT` yazmak veri yolunu kilitliyor; CS aktif düşük; GENI loopback hep 0. Yazılım (`novatek_ts_tianma_fw.bin`, stok vendor.img'den, depoda yok) ADT'ye `mkadt --touch-fw` ile gömülür, her açılışta SRAM'e hw-CRC ile indirilir.
- **Ekran:** MDP VIG0, 1080x2340, 0x5c000000; renkler takassız doğru (`sweetfb_rbswap` kullanılmaz). ABL MDP akışını (SMMU SID 0x400) RAM'e birebir eşliyor → `sweetfb_zerocopy=1` iOS yüzeyini doğrudan tarar (kopya yok, 60 Hz). `sweetfb_scale=1` VIG0 QSEED3-lite ölçekleyicisiyle 1125x2436 iPhone X tuvalinin tamamını panele sığdırır (ana ekran çubuğu görünür, dokunmatik doğrusal). `sweetfb_native=1` kullanılamaz (backboardd AppleM2ScalerCSCDriver arar).
- **Önerilen açılış:** `tools/boot-now.sh RUN TAG "emmcdma=1 sweetfb_zerocopy=1 sweetfb_scale=1 sweetfb_hz=60 sweetfb_noconsole=1"`.
- **Saat:** PM6125 RTC (0x6048) Android tarafından ayarlanmıyor; `ginkgo_epoch` boot-arg'ı (tools/boot-now.sh açılış anında yazar) + uptime.
- **Shim deney döngüsü:** `ginkgo/shim`, `SHIM_CFLAGS=-DSPITEST ./build.sh` → yerelde saniyeler, sonuçlar iri yazıyla ekranda; donanım denemeleri 15 dakikalık CI derlemesi yerine burada.

Araçlar (`ginkgo/tools`): `boot-now.sh RUN TAG "boot-args"` (imajı kurar, saati yazar, `fastboot boot`; hiçbir şey flash'lanmaz), `make-root.sh` (IPSW'den HFS+ kök imajı; sudo), `syncheck.sh` (sürücüyü göndermeden önce clang sözdizimi kontrolü), `cam-record.sh` (ikinci bir Android telefonun kamerasından scrcpy ile ekran kaydı).

# Kurulum ve devam (2026-12-02)

- Telefonun `boot` bölümüne kernel run 46784220013 + önerilen boot-args yazıldı; telefon güç tuşuyla iOS açıyor. Stok boot yedeği ile geri dönülebilir (`fastboot flash boot boot.img`).
- GPU (Adreno 610) araştırması askıda: güç/saat, register erişimi, RPM GLINK istemcisi (`ginkgo/shim/rpmtest.c`), TZ zap kabulü, GPU SMMU CB0 sayfa tablosu çalışıyor; ama GPU hiç bellek isteği göndermiyor (GBIF_HALT_ACK 3, SQE başlamıyor). Sıradaki fikir: downstream KGSL `adreno_a6xx.c` incelemesi.
- Bilinen eksik: saat her açılışta yazma anından başlıyor (RTC ofseti için çekirdek değişikliği gerekli).
