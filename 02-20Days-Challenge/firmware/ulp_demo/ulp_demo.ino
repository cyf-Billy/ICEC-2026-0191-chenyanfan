// 极致省电演示固件 · ESP32
//
// 目的：在同一块板子上演示"功耗四档"，并能用串口命令现场切换对比。
//
//   档 1  基准      240MHz，WiFi/BT 开，全速跑            （几十~上百 mA）
//   档 2  省电      80MHz，WiFi/BT 全关，主频降一半        （约 20~30 mA）
//   档 3  浅睡      定时器 2 秒唤醒一次，RAM 保持          （约 0.8~2 mA）
//   档 4  深睡      定时器 10 秒唤醒，CPU 断电只留 RTC     （MCU 约 10~20 µA）
//
// 重要说明（务必读）
// ------------------
// 开发板（DevKit）上有三样东西会在睡眠时持续耗电，它们不属于 MCU：
//   ① AMS1117 LDO 的静态电流（约 1~5 mA，视型号）
//   ② CH340 串口芯片（约 1~2 mA，且与 MCU 供电并联）
//   ③ 电源指示灯 LED（约 1~3 mA）
//
// 所以：**在这块 DevKit 上用万用表测，深睡时读数往往是 2~6 mA，
// 而不是手册上的 10 µA。** 这是板子的开销，不是 MCU 的。
//
// 要真正测到 µA 级，三种办法（按可行性排序）：
//   ① 断开 LED 与 CH340 的供电跳线（部分板子有）
//   ② 从 3V3 引脚直接给 ESP32-WROOM 模组供电，绕过 LDO 与 CH340
//   ③ 换裸模组 + 外接 USB-TTL，分开供电
//
// 本固件的作用是把"MCU 侧"的功耗降到最低，便于对比；板级开销需另行处理。
//
// 退出方式：
//   档 3（浅睡）—— 每次醒来有 250 ms 命令窗口，可直接发 1/2/4 切换
//   档 4（深睡）—— 睡眠期间串口收不到数据，必须按板上 RST 复位，复位后回到档 1

#include <WiFi.h>
#include <esp_sleep.h>
#include <esp_wifi.h>
#include <esp_bt.h>

// ---------- RTC 内存（深睡不丢）----------
RTC_NOINIT_ATTR uint32_t g_bootCount;     // 上电/唤醒次数
RTC_NOINIT_ATTR uint32_t g_deepWakeCount; // 深睡唤醒次数

// ---------- 配置 ----------
#define SERIAL_BAUD        115200
#define LIGHT_SLEEP_MS     2000      // 浅睡 2 秒亮一次屏（串口可看）
#define DEEP_SLEEP_S       10        // 深睡 10 秒醒一次
#define ECO_CPU_MHZ        80        // 省电档主频
#define WAKE_BTN_GPIO      0         // BOOT 键（GPIO0）可手动唤醒

// ---------- 当前档位（存 RTC，唤醒后仍保留）----------
RTC_NOINIT_ATTR uint8_t g_mode;

void disableRadios() {
  WiFi.mode(WIFI_OFF);
  WiFi.disconnect(true);
  esp_wifi_stop();
  esp_bt_controller_disable();
  esp_bt_controller_deinit();
}

void printWakeCause() {
  esp_sleep_wakeup_cause_t c = esp_sleep_get_wakeup_cause();
  const char *s = "上电/复位";
  switch (c) {
    case ESP_SLEEP_WAKEUP_TIMER:  s = "定时器唤醒"; break;
    case ESP_SLEEP_WAKEUP_EXT0:   s = "外部 GPIO0 唤醒"; break;
    case ESP_SLEEP_WAKEUP_TOUCHPAD: s = "触摸唤醒"; break;
    default: break;
  }
  Serial.printf("[wake] 原因=%s  总启动=%u  深睡次数=%u\n", s, g_bootCount, g_deepWakeCount);
}

void applyMode(uint8_t m) {
  g_mode = m;
  switch (m) {
    case 1:   // 基准
      setCpuFrequencyMhz(240);
      WiFi.mode(WIFI_STA);
      Serial.println("[mode 1] 基准：240MHz + WiFi 开。预期 几十~上百 mA");
      break;

    case 2:   // 省电
      disableRadios();
      setCpuFrequencyMhz(ECO_CPU_MHZ);
      Serial.println("[mode 2] 省电：80MHz + WiFi/BT 全关。预期 20~30 mA");
      break;

    case 3:   // 浅睡
      disableRadios();
      setCpuFrequencyMhz(ECO_CPU_MHZ);
      Serial.printf("[mode 3] 浅睡：每 %d ms 醒一次，RAM 保持。预期 0.8~2 mA\n", LIGHT_SLEEP_MS);
      break;

    case 4:   // 深睡
      disableRadios();
      Serial.printf("[mode 4] 深睡：每 %d 秒醒一次，CPU 断电。MCU 预期 10~20 uA\n", DEEP_SLEEP_S);
      Serial.println("         （注意：DevKit 板载 LDO/CH340/LED 另有 2~6 mA，测到的是板级总和）");
      Serial.println("         （退出方式：按板子上的 RST 键，复位后回到档 1）");
      break;

    default:
      Serial.println("[mode ?] 未知档位");
      break;
  }
}

void doLightSleep() {
  Serial.printf("  浅睡中… （启动次数 %u）\n", g_bootCount);
  Serial.flush();
  esp_sleep_enable_timer_wakeup((uint64_t)LIGHT_SLEEP_MS * 1000ULL);
  esp_light_sleep_start();          // 回来后从这里继续，RAM 不丢

  Serial.printf("  已醒，主频 %d MHz\n", getCpuFrequencyMhz());

  // 关键：睡眠期间 UART 收到的数据会丢失，所以每次醒来留一个命令窗口，
  // 否则一旦进入档 3 就再也切不出去（只能按 RST）。
  uint32_t t0 = millis();
  while (millis() - t0 < 250) {
    if (Serial.available()) {
      char c = (char)Serial.read();
      if (c >= '1' && c <= '4') { applyMode(c - '0'); return; }
      if (c == 's') {
        Serial.printf("[status] 档位=%u 主频=%dMHz 启动=%u 深睡=%u\n",
                      g_mode, getCpuFrequencyMhz(), g_bootCount, g_deepWakeCount);
      }
      if (c == 'r') { applyMode(1); return; }
    }
    delay(5);
  }
}

void doDeepSleep() {
  g_deepWakeCount++;
  Serial.printf("  进入深睡 %d 秒…（深睡第 %u 次）\n", DEEP_SLEEP_S, g_deepWakeCount);
  Serial.flush();

  // RTC 定时器唤醒
  esp_sleep_enable_timer_wakeup((uint64_t)DEEP_SLEEP_S * 1000000ULL);
  // 另外允许 BOOT 键手动唤醒（GPIO0 低电平）
  esp_sleep_enable_ext0_wakeup((gpio_num_t)WAKE_BTN_GPIO, 0);

  esp_deep_sleep_start();           // 不返回，复位后从 setup 重新跑
}

void setup() {
  Serial.begin(SERIAL_BAUD);
  delay(300);

  // ---- 关键修正：区分"真上电"和"深睡唤醒" ----
  // RTC_NOINIT_ATTR 变量在真正的上电/复位时【不会被清零】，
  // 读到的是内存里的随机内容（第一次实测就跳出了 3 亿次启动）。
  // 所以必须先看唤醒原因，只有深睡唤醒才沿用旧值。
  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  if (cause == ESP_SLEEP_WAKEUP_UNDEFINED) {   // 上电 / 手动复位 / 烧录后重启
    g_bootCount     = 0;
    g_deepWakeCount = 0;
    g_mode          = 1;                        // 回到基准档，避免沿用随机档位
  }
  g_bootCount++;                    // RTC 内存，深睡不丢

  Serial.println();
  Serial.println("=========================================");
  Serial.println(" 极致省电演示 · ESP32-D0WD-V3");
  Serial.println("=========================================");
  Serial.printf("[boot] 芯片 %s rev%03d  主频 %d MHz\n",
                ESP.getChipModel(), ESP.getChipRevision(), getCpuFrequencyMhz());
  printWakeCause();

  // 若 RTC 里没有有效档位（首次上电是随机值），回到档 1
  if (g_mode < 1 || g_mode > 4) g_mode = 1;

  // 深睡唤醒后：保持档 4 继续睡，避免"醒了就退化成档 1"
  if (g_mode == 4) {
    Serial.println("[mode 4] 继续深睡循环");
    delay(50);
    doDeepSleep();
  }

  applyMode(g_mode);
  Serial.println("-----------------------------------------");
  Serial.println("串口命令：1/2/3/4 切换档位，s 查看状态，r 复位到档1");
  Serial.println("-----------------------------------------");
}

void loop() {
  // 串口命令
  if (Serial.available()) {
    char c = (char)Serial.read();
    if (c >= '1' && c <= '4') {
      applyMode(c - '0');
    } else if (c == 's') {
      Serial.printf("[status] 档位=%u 主频=%dMHz 启动=%u 深睡=%u 空闲内存=%u\n",
                    g_mode, getCpuFrequencyMhz(), g_bootCount, g_deepWakeCount,
                    ESP.getFreeHeap());
    } else if (c == 'r') {
      applyMode(1);
    }
  }

  switch (g_mode) {
    case 1:
      delay(1000);
      break;

    case 2:
      delay(2000);        // 省电档：少唤醒
      break;

    case 3:
      doLightSleep();
      break;

    case 4:
      doDeepSleep();      // 不返回
      break;

    default:
      delay(1000);
      break;
  }
}
