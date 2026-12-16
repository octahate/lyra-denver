# Denver KMP-284RO (Buildwin AX3295B) — Complete Hardware API & Register Reference

- **Target Flash Dump**: [denver-kmp284-flash-pass1.bin](file:///Volumes/ExternalDrive/Documents/denver_media_player/denver-kmp284-flash-pass1.bin) (`8,388,608` bytes = 8 MB SPI NOR flash dump, SHA-256 `d61167603defa3fd8fc61ddb0d73da723b142391d64a4b216ab06c9cf6136acb`; identical to [denver_stock_verified.bin](file:///Volumes/ExternalDrive/Documents/denver_media_player/denver_hardware_lab_04_3/denver_stock_verified.bin))
- **CPU / SoC**: Buildwin `AX3295B` (OpenRISC 1000 `or1k` 32-bit RISC core, little-endian instruction stream in flash/RAM, 144 MHz system PLL `0x08954400`)
- **Executable RAM Window**: `0x02002000..0x0207FE7F` (mapped from SPI flash `0x00002000..0x0007FE7F`)
- **Verified Safe USB RAM Scratch Window**: `0x0207DE88..0x0207E19F` (`792` bytes: `0..463` executable dispatcher code uploaded once per session, `464..783` non-executable data & native `l.jalr` mailbox, `784..791` guard tail)

---

## 1. OpenRISC Special Purpose Register (SPR) Hardware Map (`l.mfspr` / `l.mtspr`)

Unlike memory-mapped SoCs, the Buildwin `AX3295B` maps **all on-chip peripheral registers into the OpenRISC Special Purpose Register (SPR) address space** accessed via `l.mfspr` (`op=0x2D`) and `l.mtspr` (`op=0x30`) across **291 HAL functions**:

| SPR Range | Hardware Block | Key Registers & Bitfields | Primary HAL Functions |
| :--- | :--- | :--- | :--- |
| `0x0011`, `0x0018` | **CPU Supervision** | Stock interrupt control requires separate verification | No verified callable entry points |
| `0x1800..0x181C` | **I-Cache Controller** | `0x1800`: Ctrl (`bit 0` En, `bit 1` Inv), `0x1818`/`0x181C`: Line Flush | `0x02039AD0` (`icache_init`), `0x02039B58` (`icache_flush_range`) |
| `0x2000..0x201C` | **D-Cache Controller** | `0x2000`: Ctrl, `0x2004`/`0x2008`: Writeback/Invalidate Range | `0x02039B14` (`dcache_init`), `0x02039BD4` (`dcache_flush_range`) |
| `0x4800..0x4814` | **PIC (Interrupt Controller)** | `0x4800`: IRQ Enable Mask, `0x4804`: Pending, `0x4810`: Priority | `0x02039898` (`hal_irq_enable(irq, en)`), `0x02039990` (`irq_dispatch`) |
| `0x8000..0x8110` | **GPIO Controller (Ports 0..5)** | `0x8000+(p<<2)`: DATA, `0x8040`: DIR, `0x8080`: PULL, `0x80E0`: DRV | `0x0203AA8C..0x0203AF58`, `0x02045848..0x0204590C` |
| `0x8340..0x83CC` | **Pin Mux (PMAP) & Wake IRQs** | `0x8340..0x8350`: Pad Mux, `0x83C0..0x83CC`: Wakeup Pin IRQ (`IRQ 7`) | `0x0203A7D8` (`hal_gpio_pmap`), `0x0203B114`, `0x0203B244` |
| `0x8800..0x88BC` | **System Clocks, PCON & LDOs** | `0x8814`: XOSC/RTC 32kHz, `0x8824`/`0x8828`: PCON Clock Gates, `0x8868..0x8874`: Analog/VDDRTC/BGO LDOs | `0x02039F68` (`hal_pcon_clk_gate`), `0x0203B2E0..0x0203B5DC` |
| `0x88E0..0x88EC` | **IRTCC Bridge & USB VBUS** | `0x88E0 bit 8`: IRTCC CS, `0x88E0 bit 21`: **USB 5V VBUS Plug Status**, `0x88E8`: IRTCC Shift Data | `0x0203CDF0..0x0203D648` (`hal_irtcc_*`, `hal_usb_vbus_get`) |
| `0x8900..0x892C` | **WDT & PMU Power Control** | `0x8900`: WDT Ctrl (`0x5001D` kick / `0x50000` stop), `0x8920..0x892C`: PMU Power-Down | `0x0203A750` (`wdt_start`), `0x0203A788` (`wdt_kick`), `0x0203A12C` (`poweroff`) |
| `0x9000..0x903C` | **SPI0 Controller (Flash)** | `0x9000`: CFG, `0x9004`: BAUD, `0x9008`: STAT, `0x900C`: TX/RX FIFO | `0x0203C81C..0x0203CD70`, `0x02049880..0x02049BC0` |
| `0x9080..0x908C` | **UART0 (Debug Console)** | `0x9080`: CTRL, `0x9084`: BAUD, `0x9088`: PND (`bit 1` TX done), `0x908C`: TXDAT | `0x0203B5E0..0x0203B780`, `0x0204A1CC..0x0204A7D0` (`uart_printf`) |
| `0x9090..0x90DC` | **UART1 / High-Speed Serial** | `0x9090`: CTRL, `0x9094`: BAUD (`144MHz / baud - 1`) | `0x0203DCDC..0x0203DFD8` |
| `0x9100..0x9120` | **AUADC (Microphone ADC)** | `0x9100`: CTRL, `0x9104`: GAIN, `0x9108`:SR, `0x9114..0x9120`: DMA (`IRQ 12`) | `0x0203E8C8..0x0203ECA0`, `0x02045690..0x02045780` |
| `0x9140..0x9160` | **Audio DAC (Speaker/HP)** | `0x9140`: CTRL, `0x9144`: GAIN, `0x9148`: CFG, `0x9150..0x9160`: FIFO DMA (`IRQ 11`) | `0x0203E14C..0x0203E670`, `0x020454A0..0x0204568C` |
| `0x9170..0x9178` | **SARADC (12-Ch 10-bit ADC)** | `0x9170`: ADCCON (ch, baud, en), `0x9174`:kick/busy, `0x9178`: 10-bit ADCDAT | `0x0203E7B4..0x0203E870`, `0x02045320` (`hal_adc_read_ch`) |
| `0x9800..0x9838` | **Timers 0..3 & PWM** | `0x9800+(t<<4)`: TMRCON, TMRPR, TMRCNT, TMRPWM (`IRQs 0..3`) | `0x0203B8D8..0x0203BBB0`, `0x0203BC44..0x0203C0E0` |
| `0x9840..0x9868` | **USB 2.0 PHY & Bus DMA** | USB SIE / Endpoint DMA engine (`IRQ 4`) | `0x0203F030..0x0203F97C`, `0x02050FE4..0x0205420C` |
| `0x9880..0x989C` | **SD / MMC0 Host Controller**| `0x9880`: CFG0, `0x9884`: CFG1, `0x9888`: STA, `0x988C`: CMD, `0x9890`: ARG, `0x9894`: DMA | `0x0206C61C..0x0206CC78`, `0x02048B18..0x02049800` |
| `0x9900..0x9908` | **Monotonic Hardware Tick** | `0x9900`: CTRL, `0x9904`: PR (`0xFFFFFFFF`), `0x9908`: **32-bit Tick Counter** | `0x0203BBD4` (`init`), `0x0203BC08` (`reset`), `0x0203BC28` (`get`) |
| `0xA000..0xA064` | **USB 2.0 Endpoint FIFOs** | Indexed Endpoint CSRs & FIFOs (`EP0..EP3`, SCSI `0xCD` Vendor Hook) | `0x0203F100..0x0203F97C`, `0x02052128` (`scsi_0xcd_dispatch`) |
| `0xA800..0xA86C` | **Display Engine (`DE`)** | Video YUV + 3 OSD Layer Blending, Palette, CSC, Framebuffers (`IRQ 18`) | `0x0203C194..0x0203C750`, `0x02042864..0x02042E70`, `0x0204A83C..0x0204ADFC` |
| `0xB000..0xB19C` | **LCD Controller (`ST7789V`)** | MCU 8080 8-bit Bus, TE Sync, Window (`320x240`), DMA Kick (`IRQ 17`) | `0x02041640..0x02042548`, `0x02045C10..0x02047E00` |
| `0xB800..0xC144` | **CSI / ISP Camera Interface**| Parallel DVP Sensor Timing, Color Matrix, AWB/AE, Frame DMA (`IRQ 22`) | `0x02043830..0x020451D0` |
| `0xC800..0xC88C` | **MJPEG Hardware Codec** | Hardware JPEG Encoder & Decoder Bitstream/YUV DMA (`IRQ 9`) | `0x020408A8..0x020413F8`, `0x0204B500..0x0204CB00` |
| `0xD000..0xD018` | **Hardware I2C0 Master** | `0xD000`: I2CCON, `0xD004`: BAUD, `0xD008`: STA, `0xD010`: TX, `0xD014`: RX | `0x0204051C..0x02040820` |

---

## 2. Device Driver Table (`flash 0x08DAAC` -> `RAM 0x0208BAF0`) & Complete `dev_ioctl` (`0x2000xxxx`) Selector Reference

At boot (`0x02000204..0x02000274` in [denver-kmp284-flash-pass1.bin](file:///Volumes/ExternalDrive/Documents/denver_media_player/denver-kmp284-flash-pass1.bin)), `dev_open` (`0x0200240C`) opens the 8-entry Buildwin SDK device table stored at flash offset `0x08DAAC..0x08DB68` (`RAM 0x0208BAF0..0x0208BBB0`), where each 24-byte entry is `{ char name[12]; uint32_t flags; uint32_t (*init)(void); int32_t (*ioctl)(uint32_t dev, uint32_t cmd, uint32_t arg); }`:

| Slot | Flash Offset | RAM Entry | Name in `.bin` | `init` Fn | `ioctl` Fn | Physical Hardware vs. SDK Stub Notes |
| :---: | :--- | :--- | :--- | :--- | :--- | :--- |
| 0 | `0x08DAAC` | `0x0208BAF0` | `"battery"` | `0x02002B64` | `0x020027F0` | **POPULATED**: SARADC ch 9 (`VBAT`) & ch 11 (`VBG`), mV at `0x020970C8` (`0x02002EB8`), level `0..5` at `0x0208BAA0` |
| 1 | `0x08DAC4` | `0x0208BB08` | `"sd-card"` | `0x0200260C` | `0x02002794` | **POPULATED**: SD/TF card slot presence status (`0x02049364`) |
| 2 | `0x08DADC` | `0x0208BB20` | `"lcd"` | `0x02002CD8` | `0x02002AB8` | **POPULATED**: ST7789V 320x240 LCD reset (`PE11` in `0x02002C60`) & backlight (`PA6` mask `0x40`, state at `0x0208BAA4`) |
| 3 | `0x08DAF4` | `0x0208BB38` | `"usb"` | `0x0200276C` | `0x02002724` | **POPULATED**: USB 5V VBUS plug/charging sense (`SPR 0x88E0 bit 21` via `0x0203D648`) |
| 4 | `0x08DB0C` | `0x0208BB50` | `"led"` | `0x020025F4` | `0x02002A60` | **UNPOPULATED SDK STUB**: `init` (`0x020025F4`) is a no-op (`r11=0; jr r9`); `ioctl` toggles `PA7` (`0x80`), no physical LED on KMP-284RO |
| 5 | `0x08DB24` | `0x0208BB68` | `"cmos-sensor"`| `0x00000000` | `0x02002E20` | **POPULATED**: Single 180° rotating CMOS camera (AUSEK AD-AC100 OEM: BYD `BF3903`/`BF3A03` `Chip ID 0x39` @ I2C `0x42/0x43`, `640x480`, 180° lens rotation switch on `PB5`, sensor `PWDN` on `PE10`) |
| 6 | `0x08DB3C` | `0x0208BB80` | `"ad-key"` | `0x02002624` | `0x0200317C` | **POPULATED**: `ADC_CH3` resistor ladder (`UP`=35, `DOWN`=34, table at `0x0208BB84`) + `PB0` Power/Home key (`41`) |
| 7 | `0x08DB54` | `0x0208BB98` | `"ir"` | `0x020026E0` | `0x02002998` | **UNPOPULATED SDK STUB**: Leftover Buildwin dashcam SDK entry that also toggles `PA7` (`0x80`), no physical IR LED on KMP-284RO |

### Complete `dev_ioctl` Command Selector Table

| Selector (`r4`) | Target Driver (`ioctl` Fn) | Argument (`r5`) | Operation & Side Effects | Live USB Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x20000001` | `sd-card` (`0x02002794`) | `uint32_t *out` | Writes SD card ready/present flag (`0` or `1`) to `*r5`; returns `0` | **SAFE** |
| `0x20000002` | `usb` (`0x02002724`) | `uint32_t *out` | Calls `0x0203D648` (`(SPR[0x88E0]>>21)&1`), writes USB 5V VBUS / charging plug state (`0` or `1`) to `*r5` | **SAFE** |
| `0x20000003` | `battery` (`0x020027F0`) | `uint32_t *out` | Samples SARADC ch 9 & 11; accumulates 16 samples in `0x020970A8..AC` (returns `-1` on samples `1..15`, updates `0x020970C8` mV and writes bucket `0..5` to `*r5` on 16th sample) | **SAFE** |
| `0x20000004` | `lcd` (`0x02002AB8`) | `uint32_t on_off` | Sets LCD backlight (`r5=1` ON, `r5=0` OFF) on `GPIO0` bit 6 (`0x40`), updates `0x0208BAA4` | **SAFE** (keep `1` so screen stays lit) |
| `0x00000009` | `ad-key` (`0x0200317C`) | `uint32_t *out` | Polls `ad_key` ladder (`0x020030C4`) and writes debounced key code (`0..11`) to `*r5` | **SAFE** |
| `0x2000000D` | `ad-key` (`0x0200317C`) | `uint32_t *out` | Reads raw Power/Home button (`GPIO1` bit 0) via `0x0204590C(1, 1)` and writes `0` or `1` to `*r5` | **SAFE** |
| `0x2000000F` | `cmos-sensor` (`0x02002E20`) | `uint32_t mode` | Initializes CMOS sensor & CSI capture pipeline | **AVOID** (reconfigures shared clocks/DMA) |
| `0x20000011` | `ir` (`0x02002998`) | `uint32_t on_off` | Sets IR / supplement light (`GPIO0` bit 7 `0x80`) to `r5` (`0`/`1`), caches state in `0x020970B0` | **SAFE** |
| `0x20000012` | `ir` (`0x02002998`) | `uint32_t *out` | Reads cached IR / LED state from `0x020970B0` into `*r5`; returns `0` | **SAFE** |
| `0x20000013` | `lcd` (`0x02002AB8`) | `uint32_t *out` | Reads cached LCD backlight state (`0` or `1`) from `0x0208BAA4` into `*r5`; returns `0` | **SAFE** |
| `0x20000015` | `led` (`0x02002A60`) | `uint32_t on_off` | Sets fill/status LED (`GPIO0` bit 7 `0x80`) to `r5` (`0`/`1`); returns `0` | **SAFE** |
| `0x20000063` | `csi` (`0x020448E8`) | `uint32_t en` | Enables/disables CSI frame capture interrupt (`IRQ 22`) | **AVOID** |

---

## 3. Complete Categorized Hardware Function ("API") Catalog

Every hardware-related function in the original firmware is categorized below by subsystem, with its exact RAM address, ABI signature (`r3..r8` inputs, `r11` return value), hardware registers/globals accessed, and live-USB safety classification.

### 3.1 CPU Core, Interrupts (PIC), Cache, WDT & Clocks (`0x02039850..0x0203B5DC`)

| Address | Function Name | Signature (`r3, r4, ... -> r11`) | Description & Hardware Access | Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x02039850` | Interrupt dispatch branch | Internal instruction | Jumps to the dispatcher's stack-restoring epilogue at `0x02039884` | **DO NOT CALL** |
| `0x02039878` | Interrupt dispatch callback path | Internal instruction | Finishes constructing the pointer address `0x020A2610` before an indirect call | **DO NOT CALL** |
| `0x02039898` | `hal_pic_irq_enable` | `(uint32_t irq, uint32_t en) -> void` | Sets/clears bit `irq` (`0..31`) in `SPR[0x4800]` PIC mask | **CAUTION** |
| `0x02039A6C` | `hal_sys_delay_loops`| `(uint32_t loops) -> int32_t` | Busy-wait delay loop (`6 * loops` iterations), returns `0` | **SAFE** |
| `0x02039AD0` | `hal_icache_init` | `(void) -> void` | Invalidates and enables OpenRISC I-Cache (`SPR 0x1800..0x181C`) | **CAUTION** |
| `0x02039B14` | `hal_dcache_init` | `(void) -> void` | Invalidates and enables OpenRISC D-Cache (`SPR 0x2000..0x2008`) | **CAUTION** |
| `0x02039B58` | `hal_icache_flush` | `(uint32_t addr, uint32_t len) -> void` | Flushes I-Cache lines covering `[addr, addr+len)` via `SPR 0x181C` | **SAFE** |
| `0x02039BD4` | `hal_dcache_flush` | `(uint32_t addr, uint32_t len) -> void` | Writes back / invalidates D-Cache lines covering `[addr, addr+len)` via `SPR 0x2004/0x2008` | **SAFE** |
| `0x02039F68` | `hal_pcon_clk_gate` | `(uint32_t periph_id, uint32_t en) -> void`| Controls peripheral clock gates in `SPR 0x8824` (`id 0..31`) & `SPR 0x8828` (`id 32+`) | **CAUTION** |
| `0x0203A12C` | `hal_pmu_poweroff` | `(uint32_t mode) -> void` | Disables WKO power-hold (`0x0203D49C(0)`) & writes `SPR 0x8920..0x892C` to cut main power | **FORBIDDEN** |
| `0x0203A750` | `hal_wdt_start` | `(uint32_t timeout_sel) -> void` | Configures and starts hardware watchdog timer (`SPR 0x8900`) | **SAFE** |
| `0x0203A76C` | `hal_wdt_stop` | `(void) -> void` | Writes `0x50000` to `SPR 0x8900` to stop watchdog timer | **SAFE** |
| `0x0203A788` | `hal_wdt_kick` | `(void) -> void` | Writes `0x5001D` to `SPR 0x8900` to reset watchdog counter | **SAFE** |

### 3.2 GPIO, Pin Mux (PMAP) & External Wake Interrupts (`0x0203A7D8..0x0203B2DC`, `0x02045848..0x0204590C`)

| Address | Function Name | Signature (`r3, r4, ... -> r11`) | Description & Hardware Access | Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x0203A7D8` | `hal_gpio_pmap` | `(uint32_t group, uint32_t mux) -> void` | Configures peripheral pad routing in `SPR 0x8340..0x8350` | **CAUTION** |
| `0x0203ACB8` | `hal_gpio_dir_set` | `(uint32_t port, uint32_t mask, uint32_t dir) -> void` | Sets pin direction (`0`=out, `1`=in) in `SPR[0x8040 + (port<<2)]` | **CAUTION** |
| `0x0203AD48` | `hal_gpio_pull_set` | `(uint32_t port, uint32_t mask, uint32_t pull) -> void`| Configures pull-up/down resistors in `SPR[0x8080 + (port<<2)]` | **CAUTION** |
| `0x0203AF58` | `hal_gpio_data_set` | `(uint32_t port, uint32_t mask, uint32_t val) -> void` | Sets/clears output pins in `SPR[0x8000 + (port<<2)]` | **CAUTION** |
| `0x0203B01C` | `hal_gpio_data_get` | `(uint32_t port, uint32_t mask) -> uint32_t` | Reads input pin state from `SPR[0x8000 + (port<<2)] & mask`, returns `0` or `1` | **SAFE** |
| `0x02045848` | `hal_gpio_init_out` | `(uint32_t port, uint32_t mask, uint32_t dir, uint32_t pull) -> void` | High-level GPIO pin configuration wrapper | **CAUTION** |
| `0x020458DC` | `hal_gpio_write` | `(uint32_t port, uint32_t mask, uint32_t val) -> void` | High-level GPIO output write wrapper (`0x0203AF58`) | **CAUTION** |
| `0x0204590C` | `hal_gpio_read` | `(uint32_t port, uint32_t mask) -> uint32_t` | High-level GPIO input read (`0x0203B01C`), **completely safe for any port/pin!** | **SAFE** |

### 3.3 Hardware Timers, PWM & Monotonic Tick Counter (`0x0203B8D8..0x0203C0E0`, `0x0204A0A4..0x0204A1C8`)

| Address | Function Name | Signature (`r3, r4, ... -> r11`) | Description & Hardware Access | Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x0203B8D8` | `hal_timer_start` | `(uint32_t tmr, uint32_t hz, void *cb) -> int32_t` | Configures Timer `0..3` (`SPR[0x9800+(tmr<<4)]`), registers ISR at `0x020A261C` | **CAUTION** |
| `0x0203B9D4` | `hal_timer_stop` | `(uint32_t tmr) -> int32_t` | Stops Timer `0..3` and disables its PIC interrupt | **CAUTION** |
| `0x0203BBD4` | `hal_tick_init` | `(void) -> void` | Starts 32-bit hardware monotonic tick counter (`SPR 0x9900..0x9908`) | **SAFE** |
| `0x0203BC08` | `hal_tick_reset` | `(void) -> void` | Resets `SPR[0x9908]` hardware tick counter to `0` | **SAFE** |
| `0x0203BC28` | `hal_tick_get_raw` | `(void) -> uint32_t ticks` | Reads live 32-bit hardware tick counter from `SPR[0x9908]` into `r11` | **SAFE** |
| `0x0204A15C` | `hal_tick_get` | `(void) -> uint32_t ticks` | High-level wrapper around `0x0203BC28` returning `SPR[0x9908]` | **SAFE** |
| `0x0203BC44` | `hal_pwm_config` | `(uint32_t tmr, uint32_t pin, uint32_t period, uint32_t duty) -> int32_t` | Configures hardware PWM generator on Timer `0..3` (`SPR 0x9800..0x9838`) | **CAUTION** |
| `0x0204A17C` | `hal_pwm_start` | `(uint32_t tmr, uint32_t pin, uint32_t period, uint32_t duty) -> int32_t` | High-level wrapper for `0x0203BC44` | **CAUTION** |

### 3.4 Internal Real-Time Clock (`IRTCC` / `RTC`) (`0x0203CDF0..0x0203D648`, `0x02047E50..0x02048B14`)

| Address | Function Name | Signature (`r3, r4, ... -> r11`) | Description & Hardware Access | Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x0203CFDC` | `hal_irtcc_read_cmd` | `(uint8_t cmd, uint8_t *buf, uint8_t len) -> void` | Reads `len` bytes from IRTCC serial bridge (`SPR 0x88E0..0x88EC`) | **SAFE** |
| `0x0203D064` | `hal_irtcc_write_cmd`| `(uint8_t cmd, const uint8_t *buf, uint8_t len) -> void`| Writes `len` bytes to IRTCC serial bridge | **CAUTION** |
| `0x0203CE90` | `hal_irtcc_read_nvram`| `(uint8_t off, uint8_t *buf, uint8_t len) -> void` | Reads battery-backed IRTCC NVRAM (cmd `0x52` `'R'`) | **SAFE** |
| `0x0203CF40` | `hal_irtcc_write_nvram`| `(uint8_t off, const uint8_t *buf, uint8_t len) -> void`| Writes battery-backed IRTCC NVRAM (cmd `0x53` `'S'`) | **CAUTION** |
| `0x0203D400` | `hal_rtc_cnt_get` | `(void) -> uint32_t rtc_sec` | Reads live 32-bit hardware RTC seconds counter via IRTCC cmd `0xE0` into `r11` | **SAFE** |
| `0x0203D454` | `hal_rtc_cnt_set` | `(uint32_t rtc_sec) -> void` | Writes 32-bit hardware RTC seconds counter via IRTCC cmd `0xF0` | **SAFE** |
| `0x02047F28` | `hal_rtc_time_ptr` | `(void) -> HAL_RTC_TIME_T *` | Returns pointer `0x0209EA10` to live 12-byte RTC struct `{year:u16, mon:u8, day:u8, hour:u8, min:u8, sec:u8, pad:u8, sec_cnt:u32}` | **SAFE** |
| `0x02047F44` | `hal_rtc_time_get` | `(HAL_RTC_TIME_T *out) -> void` | Copies 12-byte live `HAL_RTC_TIME_T` from `0x0209EA10` into `*out` | **SAFE** |
| `0x02047F78` | `hal_rtc_second_get` | `(void) -> uint32_t sec_cnt` | Returns cached 32-bit RTC seconds count from `0x0209EA18` | **SAFE** |
| `0x02047F98` | `hal_rtc_time_to_str`| `(const HAL_RTC_TIME_T *t) -> char *` | Formats `t` as `"YYYY/MM/DD HH:MM:SS\0"` at `0x0209E9FC` and returns `0x0209E9FC` | **SAFE** |
| `0x02048558` | `hal_rtc_sec_to_time`| `(uint32_t sec, HAL_RTC_TIME_T *out) -> void` | Converts seconds since 2000-01-01 into calendar fields in `*out` | **SAFE** |
| `0x020487C8` | `hal_rtc_time_to_sec`| `(const HAL_RTC_TIME_T *t) -> uint32_t sec` | Converts calendar fields in `*t` into seconds since 2000-01-01 | **SAFE** |
| `0x020488D8` | `hal_rtc_time_set` | `(const HAL_RTC_TIME_T *t) -> void` | Updates `0x0209EA10` and writes hardware RTC counter via `0x0203D454` | **SAFE** |

### 3.5 SARADC, Battery Monitor, USB VBUS & `ad-key` Buttons (`0x02002724..0x020031C8`, `0x0203E7B4..0x0203E870`, `0x02045320`)

| Address | Function Name | Signature (`r3, r4, ... -> r11`) | Description & Hardware Access | Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x0203E7B4` | `hal_saradc_set_ch` | `(uint32_t ch) -> void` | Selects SARADC channel `0..11` in `SPR[0x9170]` | **SAFE** |
| `0x0203E828` | `hal_saradc_kick` | `(void) -> void` | Starts single SARADC conversion (`SPR[0x9174]`) | **SAFE** |
| `0x0203E860` | `hal_saradc_read` | `(void) -> uint32_t adc_10bit` | Reads 10-bit conversion result from `SPR[0x9178]` | **SAFE** |
| `0x02045320` | `hal_adc_read_ch` | `(uint32_t ch) -> int32_t adc_val` | Selects channel `ch`, kicks conversion, waits (`<=4096` polls), returns 10-bit ADC value (`ch 3` = AD-key buttons, `ch 9` = VBAT, `ch 11` = VBG) | **SAFE** |
| `0x02002724` | `usb_dev_ioctl` | `(uint32_t dev, 0x20000002, uint32_t *out) -> int32_t` | Writes USB 5V VBUS / charging plug state (`0`/`1`) into `*out` | **SAFE** |
| `0x0203D648` | `hal_usb_vbus_get` | `(void) -> uint32_t vbus_on` | Reads `(SPR[0x88E0] >> 21) & 1` directly and returns `1` (USB plugged/charging) or `0` | **SAFE** |
| `0x020027F0` | `battery_dev_ioctl` | `(uint32_t dev, 0x20000003, uint32_t *out) -> int32_t` | Accumulates 16 ADC ch 9/11 samples in `0x020970A8..AC`; updates `0x020970C8` (mV) & `0x0208BAA0` (bucket `0..5`) on every 16th call | **SAFE** |
| `0x02002EB8` | `battery_mv_get` | `(void) -> uint32_t mv` | Returns cached calibrated battery voltage in millivolts (`*(uint32_t *)0x020970C8`) | **SAFE** |
| `0x02002ED8` | `adkey_adc_get` | `(void) -> uint32_t adc_ch3` | Returns last raw `ADC_CH3` reading (`*(uint32_t *)0x020970A4`) from AD-key button scanner | **SAFE** |
| `0x02002EF8` | `ad_key_scan_raw` | `(void) -> int32_t key_code` | Checks `GPIO_PB0` (`0x0204590C(1, 1)` -> key `41` Power/Home), else reads `ADC_CH3` (`0x02045320(3)` -> key `35` UP / `34` DOWN via table `0x0208BB84`) | **SAFE** |
| `0x020030C4` | `ad_key_poll_code` | `(void) -> uint32_t key_code` | Debounces `0x02002EF8` (`0x02002FF4`), updates `0x020970B4..B8` | **SAFE** |
| `0x0200317C` | `ad_key_dev_ioctl` | `(uint32_t dev, uint32_t cmd, uint32_t *out) -> int32_t` | `cmd=9`: writes debounced key code to `*out`; `cmd=0x2000000D`: writes raw `GPIO_PB0` Power/Home key state to `*out` | **SAFE** |

### 3.6 Capacitive Touch Panel (`I2C` / Bit-Bang & State Block `0x020A0230`)

| Address | Function Name | Signature (`r3, r4, ... -> r11`) | Description & Hardware Access | Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x0205B454` | `tp_init_probe` | `(void) -> int32_t` | Probes touch controllers in table `0x0208CE48` (`ICNT81`, `GSL1680`), stores active driver ptr at `0x020A0234` | **CAUTION** |
| `0x0205B6C4` | `tp_get_point` | `(uint32_t *out_xy) -> int32_t state` | Polls active touch IC (`0x020A0234`) and updates live touch struct at `0x020A0230`: `+0`: `down`, `+4`: `x`, `+8`: `y`, `+12`: `x0`, `+16`: `y0`, `+20`: `gesture`, `+24`: `released`, `+28`: `special` (`4` = `BACK` touch key) | **SAFE** (already polled by firmware timer) |

### 3.7 Audio DAC (Speaker/Headphone), Built-In Sound Effects, AUADC (Microphone) & WAV/MP3 Player (`0x0201DCDC..0x0201F954`, `0x0203E14C..0x0203ECA0`, `0x020454A0..0x02045780`, `0x02054494..0x02055200`, `0x02065154`)

| Address | Function Name | Signature (`r3, r4, ... -> r11`) | Description & Hardware Access | Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x0201F448` | `sound_effect_init_nvfs`| `(void) -> int32_t` | Loads built-in 16 kHz PCM sound effects (NVFS resource `37` = key beep, `114` = shutter chime) into heap buffers at `0x0209E0A0`/`0x0209E0A4` (lengths at `0x0209E094`/`0x0209E098`) | **SAFE** |
| `0x0201F5CC` | `sound_effect_play` | `(uint32_t id_37_or_114, uint32_t force, uint32_t wait) -> int32_t` | Plays built-in 16 kHz PCM sound effect `37` or `114` via DAC DMA ISR `0x0201DCDC` | **SAFE** (`wait=0` returns immediately) |
| `0x0201DCDC` | `sound_effect_dma_isr` | `(uint32_t irq_flags) -> void` | Feeds next 512-byte chunk from `0x0209E0A0[slot] + offset` (`0x0209E09C`) into `0x02045648`, stops DAC DMA (`0x0203E4AC`) when complete | **SAFE** (ISR callback) |
| `0x0203E260` | `hal_dac_set_rate_idx`| `(uint32_t rate_idx) -> void` | Configures Audio DAC sample rate (`idx 0..10` from table `0x0207D1F0`: `8000..48000 Hz`) in `SPR 0x915C..0x9160` | **SAFE** |
| `0x0203E2D0` | `hal_dac_enable` | `(uint32_t en) -> void` | Enables/disables Audio DAC analog & VCOM LDO (`SPR 0x915C`, `0x9160`) | **SAFE** |
| `0x0203E354` | `hal_dac_set_gain` | `(uint32_t gain_15bit) -> void` | Writes 15-bit digital gain (`0..32767`) via `0x0203E14C` and enables/mutes internal Class-AB speaker/HP amp in `SPR[0x8874]` (`|= 0xBB` when `gain != 0`, `&= 0xFF00` when `0`) | **SAFE** |
| `0x0203E3CC` | `hal_dac_dma_reload` | `(uint32_t pcm_addr, uint32_t len) -> void` | Queues next PCM buffer address (`SPR 0x9148`) and half-buffer sample count (`SPR 0x9158`) | **SAFE** |
| `0x0203E430` | `hal_dac_dma_start` | `(uint32_t pcm_addr, uint32_t len) -> void` | Starts Audio DAC FIFO DMA (`SPR 0x9140..0x9158`, enables PIC `IRQ 6`) | **SAFE** |
| `0x0203E4AC` | `hal_dac_dma_stop` | `(void) -> void` | Stops Audio DAC FIFO DMA (`SPR[0x914C]=7`) and disables PIC `IRQ 6` | **SAFE** |
| `0x0204550C` | `hal_audio_play_start`| `(uint32_t hz, uint32_t pcm_addr, uint32_t len) -> int32_t`| Validates `hz` against `0x0207D1F0` (e.g. `16000`), sets DAC sample rate & gain (`0x0209E964`), starts DAC DMA (`0x0203E430`) | **SAFE** |
| `0x020455B8` | `hal_audio_play_stop`| `(void) -> int32_t` | Mutes DAC (`0x0203E354(0)`) and stops DAC DMA (`0x0203E4AC()`), returns `0` | **SAFE** |
| `0x020455E4` | `hal_audio_set_volume`| `(uint32_t vol_0_90) -> int32_t` | Clamps volume to `0..90`, stores in `0x0209E964`, updates DAC gain & `SPR[0x8874]` amp via `0x0203E354`, returns `0` | **SAFE** |
| `0x0204566C` | `hal_audio_set_cb` | `(void *cb) -> int32_t` | Stores DAC DMA refill/completion ISR callback at `0x0209E960`, returns `0` | **SAFE** |
| `0x02054494` | `wav_player_init` | `(void) -> int32_t` | Allocates 32 KB + 24 KB audio buffers (`0x0209FFD4 + 40/44`) and initializes WAV playback state | **CAUTION** |
| `0x02065154` | `audio_codec_status` | `(void) -> uint32_t status` | Reads active MP3/WAV codec state (`*0x020A31A0`), returns `0` if idle or state byte `+29917` | **SAFE** |
| `0x0203E8C8` | `hal_auadc_init` | `(void) -> void` | Initializes Microphone Audio ADC (`SPR 0x9100..0x9120`) | **CAUTION** |

### 3.8 LCD Controller (`ST7789V`), Display Engine (`DE`) & OSD Layers (`0x02002AB8`, `0x0203C194..0x0203C750`, `0x02041640..0x02042E70`, `0x02045C10..0x02047E00`, `0x0204A83C..0x0204ADFC`)

| Address | Function Name | Signature (`r3, r4, ... -> r11`) | Description & Hardware Access | Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x02002AB8` | `lcd_dev_ioctl` | `(uint32_t dev, uint32_t cmd, uint32_t arg) -> int32_t` | `cmd=0x20000004`: sets backlight (`arg=0/1`); `cmd=0x20000013`: reads cached backlight state (`0x0208BAA4`) into `*(uint32_t*)arg` | **SAFE** |
| `0x02002C60` | `lcd_gpio_hw_reset` | `(void) -> void` | Pulses `GPIO_PE11` (`ch=4, mask=0x800`) HIGH -> 20ms -> LOW -> 50ms -> HIGH -> 50ms to hardware-reset ST7789V LCD | **CAUTION** |
| `0x0204A83C` | `hal_osd_init` | `(void) -> int32_t` | Initializes 3 OSD overlay descriptors (`20` bytes each at `0x0209297C`) | **CAUTION** |
| `0x0204ABF0` | `hal_osd_get_fb` | `(uint32_t layer_0_2, uint16_t *w, uint16_t *h) -> uint32_t fb_addr` | Writes OSD layer width/height (`320`, `240`) to `*w`/`*h` and returns active OSD framebuffer pointer (`0x020A95E0` for layer 0) in `r11` | **SAFE** |
| `0x02047034` | `hal_lcd_get_osd_fb` | `(void) -> uint32_t fb_addr` | Returns current OSD draw buffer pointer | **SAFE** |

### 3.9 SD/MMC Host Controller & FatFs Filesystem (`0x02002794`, `0x02048B18..0x02049800`, `0x0206C61C..0x0206CC78`, `0x020701C8..0x02075F00`)

| Address | Function Name | Signature (`r3, r4, ... -> r11`) | Description & Hardware Access | Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x02002794` | `sd_dev_ioctl` | `(uint32_t dev, 0x20000001, uint32_t *out) -> int32_t` | Writes SD card ready/present status (`0`/`1` via `0x02049364`) to `*out` | **SAFE** |
| `0x0207024C` | `nvfs_or_sd_open` | `(const char *path, uint32_t flags) -> int32_t fd` | Opens file on SD card (`0x020701C8`) into 4-slot `FIL` table at `0x020A05E8` (`560` B/slot), returns `fd` (`0..3`) or `-1` | **SAFE** (with `flags=1` `FA_READ`, host volume unmounted) |
| `0x02070314` | `fs_close` | `(int32_t fd) -> int32_t res` | Closes open file descriptor `fd` (`0..3`), returns `0` | **SAFE** |
| `0x0207038C` | `fs_read` | `(int32_t fd, void *buf, uint32_t len) -> int32_t bytes_read` | Reads up to `len` bytes from `fd` into `buf`, returns bytes read or `-1` | **SAFE** |
| `0x02070408` | `fs_write` | `(int32_t fd, const void *buf, uint32_t len) -> int32_t bytes_written`| Writes `len` bytes to `fd` on SD card | **CAUTION** |
| `0x0207047C` | `fs_lseek` | `(int32_t fd, int32_t offset, uint32_t whence) -> int32_t pos` | Seeks read/write pointer of `fd` (`whence=0` `SEEK_SET`), returns new offset or `-1` | **SAFE** |
| `0x0207072C` | `fs_size` | `(int32_t fd) -> int32_t byte_size` | Returns exact file size in bytes (`FIL.fsize`) for open `fd` (`0..3`), or `-1` | **SAFE** |
| `0x020707C4` | `fs_free_sectors` | `(void) -> uint32_t free_sectors` | Calls `f_getfree` and returns free 512-byte sectors on the SD card | **SAFE** |

### 3.10 CMOS Camera Sensor (`BF3903`/`BF3A03` @ `flash 0x09950C`, `I2C`), 180° Rotating Lens Switch (`GPIO_PB5`), CSI Capture & MJPEG Codec (`0x02002D24..0x02002E70`, `0x0204051C..0x020413F8`, `0x02043830..0x020451D0`, `0x0205A638..0x0205B6C0`)

The Denver KMP-284RO is a rebranded **AUSEK AD-AC100** with a **single 180-degree rotating lens barrel**. In [denver-kmp284-flash-pass1.bin](file:///Volumes/ExternalDrive/Documents/denver_media_player/denver-kmp284-flash-pass1.bin) at SPI flash offset `0x0009950C`, the firmware stores its camera sensor table (`1` sensor entry at `0x09954C`, sensor struct at `0x099594`, init table at `0x0995F4`):
- **Sensor Ident (`0x09958C`, copied to `0x020A2CE0 + 64`)**: `39 42 43 01 01 00 01 00` -> **Chip ID `0x39`** (BYD `BF3903` / `BF3A03` CMOS sensor), I2C write address `0x42`, I2C read address `0x43`, 1-byte register address (`0x01`), 1-byte data (`0x01`), ID register `0x0001`.
- **Sensor Active Config (`0x099594`, copied to `0x020A2C80`, pointer at `0x020A0220`)**: `width = 640` (`0x0280` at `+24`), `height = 480` (`0x01E0` at `+28`), `pclk = 24,000,000 Hz` (`0x016E3600` at `+4`), `fp_rotate = 0x0205B658` (at `+84` / `+0x54`).
- **180° Rotating Lens Switch (`GPIO_PB5` -> `0x02002D24`, polled by `0x0205B5EC`)**: Rotating the camera barrel between rear-facing (`0°`) and selfie-facing (`180°`) toggles **`GPIO_PB5`** (configured as input with pull-up by `0x02002DCC`). `0x0205B5EC` compares `GPIO_PB5` (`0x02002D24`) with cached byte `*(uint8_t*)0x020A0224`; when the barrel rotates, it invokes `0x0205B658(pb5)` which writes I2C register `0x31` (`MVFP` Mirror/Vertical-Flip) on the `BF3A03` sensor (`0x06` when `pb5 == 0`, `0x03` when `pb5 != 0`).

| Address | Function Name | Signature (`r3, r4, ... -> r11`) | Description & Hardware Access | Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x02002D24` | `lens_rot_gpio_get` | `(void) -> uint32_t pb5` | Reads `GPIO_PB5` (`0x0204590C(1, 0x20)`) 180-degree rotating lens position switch (`0` = rear, `1` = rotated 180° selfie) | **SAFE** |
| `0x02002D4C` | `cmos_sensor_pwdn_get` | `(void) -> uint32_t pe10` | Reads `GPIO_PE10` (`0x0204590C(4, 0x400)`) CMOS sensor `PWDN` standby pin (`0` = active, `1` = standby) | **SAFE** |
| `0x02002D74` | `cmos_sensor_pwdn_set` | `(uint32_t pwdn) -> void` | Drives `GPIO_PE10` (`ch=4, mask=0x400`) LOW (`0` = sensor active) or HIGH (`1` = sensor standby) | **SAFE** |
| `0x02002DCC` | `cmos_sensor_gpio_init`| `(void) -> void` | Configures `GPIO_PB5` (`ch=1, mask=0x20`, input pull-up) and `GPIO_PE10` (`ch=4, mask=0x400`, output driven `0`) | **SAFE** |
| `0x0205A638` | `cmos_sensor_i2c_write`| `(const uint8_t *reg_val) -> int32_t` | Writes CMOS sensor register over I2C using slave address at `0x020A022F` (`0x42`) | **SAFE** |
| `0x0205A6B4` | `cmos_sensor_i2c_read` | `(const uint8_t *reg_addr) -> uint32_t val` | Reads CMOS sensor register `*reg_addr` (e.g. `0x01` -> `0x39` Chip ID; `0x31` -> `0x06`/`0x03` flip state) over I2C (`0x42/0x43`) | **SAFE** |
| `0x0205B174` | `cmos_sensor_probe` | `(void) -> int32_t` | Enables sensor MCLK (`0x0204537C`), loads table from flash `0x09950C`, probes ID `0x39` via `0x0205A6B4`, populates `0x020A2CE0` (`*0x020A021C`) & `0x020A2C80` (`*0x020A0220`) | **SAFE** |
| `0x0205B5EC` | `sensor_rotate_poll` | `(void) -> void` | Polls `GPIO_PB5` (`0x02002D24`); if changed from `*(uint8_t*)0x020A0224`, calls `0x0205B658(pb5)` to flip sensor image 180° and updates `0x020A0224` | **SAFE** |
| `0x0205B658` | `bf3a03_set_rotate` | `(uint32_t rot) -> void` | Writes `{0xFD, 0x00}` and `{0x31, rot ? 0x03 : 0x06}` over I2C (`0x0205A638`) to flip/mirror `BF3A03` sensor 180° | **SAFE** |
| `0x020408A8` | `hal_mjpeg_enc_init` | `(void) -> void` | Initializes hardware MJPEG encoder (`SPR 0xC800..0xC88C`) | **CAUTION** |
| `0x02040D50` | `hal_mjpeg_dec_start`| `(uint32_t jpg_ptr, uint32_t y_ptr, uint32_t uv_ptr) -> int32_t` | Decodes JPEG frame via hardware MJPEG decoder | **CAUTION** |

### 3.11 System Heap Allocator, SPI Flash & Updater (`0x0201912C`, `0x02049880..0x0204A0A0`, `0x0204AE20..0x0204B200`)

| Address | Function Name | Signature (`r3, r4, ... -> r11`) | Description & Hardware Access | Safety |
| :--- | :--- | :--- | :--- | :--- |
| `0x0204AFB4` | `hal_sys_mem_alloc` | `(uint32_t size, uint32_t align) -> uint32_t ptr` | Allocates `size` bytes from system heap (`0x0209FC04`), returns RAM address or `0` | **SAFE** |
| `0x0204B098` | `hal_sys_mem_free` | `(uint32_t ptr) -> void` | Frees heap block allocated by `0x0204AFB4` and coalesces adjacent free blocks | **SAFE** |
| `0x0204B18C` | `hal_sys_mem_free_max`| `(void) -> uint32_t max_bytes` | Walks heap list at `0x0209FC04` and returns size in bytes of largest contiguous free block | **SAFE** |
| `0x02049880` | `hal_spi_flash_read` | `(uint32_t flash_addr, void *buf, uint32_t len) -> int32_t`| Reads SPI NOR flash (`SPR 0x9000..0x900C`), returns `1` on success | **CAUTION** |
| `0x0204A078` | `nvfs_free_blocks` | `(void) -> uint32_t free_blks` | Reads cached SPI flash NVFS state at `0x0209EC30` (`total - used`), returns free blocks | **SAFE** |
| `0x020499C8` | `hal_spi_flash_write`| `(uint32_t flash_addr, const void *buf, uint32_t len) -> int32_t`| Programs SPI NOR flash pages (CMD `0x02`) | **FORBIDDEN** |
| `0x02049A64` | `hal_spi_flash_erase_sector`| `(uint32_t flash_addr) -> int32_t` | Erases 4 KB / 64 KB SPI NOR flash sector (CMD `0x20`/`0xD8`) | **FORBIDDEN** |
| `0x02049B4C` | `hal_spi_flash_erase_chip`| `(void) -> int32_t` | Full-chip SPI NOR flash erase (CMD `0xC7`) | **FORBIDDEN** |
| `0x0201912C` | `fw_updater_destbin` | `(void) -> void` | Reads `DestBin.bin` from SD and overwrites SPI NOR flash | **FORBIDDEN** |
