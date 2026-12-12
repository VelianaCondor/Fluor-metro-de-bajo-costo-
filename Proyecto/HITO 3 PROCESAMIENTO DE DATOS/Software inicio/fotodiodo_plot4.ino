// fotodiodo_plot4.ino
// Fluorómetro — ESP32-S3. Señal en vivo + captura OJIP rápida con el ADC continuo.
//
// ADC: modo continuo por DMA a 83 333 muestras/s (una cada 12 µs) en GPIO2 (ADC1_CH1),
//      con la misma calibración (curve fitting) que usa analogReadMilliVolts.
// Núcleo 1: solo el ADC (lectura de tramas, promedio en vivo y captura OJIP).
// Núcleo 0: Serial (comandos e impresión).
//
// ---------------- Salida (921600 baudios) ----------------
//   t_ms,mV,led,I_mA                   fila en vivo (promedio de PROM_us)
//   #LED,t_ms,led,I_mA                 cambio del LED (t_ms = instante del ledcWrite)
//   #CFG,fotodiodo_plot4,...           configuración (al arrancar, con "?" y cada 5 s)
//   #OJIP_INI,I_mA,dur_ms,fs_Hz,oscuro_mV,n_oscuro,n_bins,t_on_ms
//   O,t_us,mV,n                        un punto de la curva (t_us desde la orden de encendido,
//                                      mV promedio del bin, n = muestras del bin)
//   #OJIP_FIN,n_bins
//   #OCUPADO / #ERR,...                avisos
//
// ---------------- Comandos (terminar con Enter) ----------------
//   500                 corriente del LED en mA (0 = apagado). Igual que antes.
//   OJIP,500,2000,50    captura: corriente (mA), duración (ms), oscuro previo (ms).
//                       Apaga el LED, mide el oscuro, enciende UNA vez, mide y apaga.
//   PROM,2000           ventana de promedio de la señal en vivo, en µs (100 – 1 000 000)
//   ?                   imprime la configuración
//
// Cambios respecto de plot3: el LED arranca APAGADO (I_INICIAL_mA = 0) y un texto que no
// es comando ya no apaga el LED, solo responde #ERR.
// Requiere el core Arduino-ESP32 3.x o posterior.

#include "esp_arduino_version.h"
#include "esp_timer.h"
#include "esp_adc/adc_continuous.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <strings.h>

#if ESP_ARDUINO_VERSION_MAJOR < 3
#error "fotodiodo_plot4 necesita el core Arduino-ESP32 3.x o posterior (ESP-IDF 5)"
#endif

// ---------------- Configuración ----------------
const int   PIN_PD = 2, PIN_LED = 5;
const int   I_INICIAL_mA = 0, I_LIMITE_mA = 1000;
const float I_MAX_mA = 3.3f * 1000.0f / 6500.0f / 0.5f * 1000.0f;
const long  BAUDIOS = 921600;

const uint32_t FS_HZ          = 83333;    // máximo del ESP32-S3
const uint32_t TRAMA_MUESTRAS = 64;       // 64 × 12 µs = 768 µs por trama
const uint32_t PROM_US_INICIAL = 2000;    // señal en vivo: ~500 filas/s

const int64_t  T_LIN_US       = 1000;     // primer ms: cada muestra es un punto
const float    K_LOG          = 0.02f;    // después: ancho del bin = 2 % del tiempo
const int      MAX_BINS       = 800;
const int64_t  OSC_ASENTAR_US = 2000;     // tras apagar el LED, se descartan 2 ms
const int      DUR_MAX_MS     = 10000;

#define BYTES_RES   SOC_ADC_DIGI_RESULT_BYTES
#define TRAMA_BYTES (TRAMA_MUESTRAS * BYTES_RES)
#define RING  256
#define RMASK (RING - 1)

// ---------------- Estado compartido ----------------
static adc_continuous_handle_t g_adc  = NULL;
static adc_cali_handle_t       g_cali = NULL;
static adc_unit_t    g_unidad;
static adc_channel_t g_canal;
static QueueHandle_t g_cola = NULL;

static volatile int      g_I_mA   = 0;
static volatile bool     g_led    = false;
static volatile uint32_t g_nprom  = 167;
static volatile uint32_t g_perdidos = 0, g_desbordes = 0;
static volatile int32_t  g_ts_q10 = 12288;   // periodo de muestreo en µs·1024

struct Fila { int64_t t_us; float raw; int16_t I; uint8_t led; uint8_t tipo; };  // tipo 0 = dato, 1 = LED

// Marca de tiempo de cada trama (escrita en la interrupción del DMA)
static volatile uint32_t isr_k = 0;
static uint32_t isr_acum = 0;
static volatile uint32_t isr_cum[RING];
static volatile int64_t  isr_t[RING];
static volatile bool     isr_desborde = false;

// Captura OJIP
enum { CAP_LIBRE, CAP_PEDIDO, CAP_OSCURO, CAP_MIDIENDO, CAP_LISTO, CAP_ERROR };
static volatile int cap_estado = CAP_LIBRE;
static int      cap_I = 500;
static int64_t  cap_dur_us = 2000000, cap_osc_us = 50000;
static int64_t  cap_t_req = 0, cap_t_on = 0;
static uint64_t osc_suma = 0;
static uint32_t osc_n = 0;
struct Bin { float t_us; float raw; uint16_t n; };
static Bin  bins[MAX_BINS];
static int  nbins = 0;
static bool bin_abierto = false;
static int64_t bin_fin_q10 = 0, bin_st_q10 = 0;
static uint32_t bin_sr = 0;
static uint16_t bin_n = 0;

// ---------------- LED ----------------
static int64_t aplicarLED(int mA) {
  mA = constrain(mA, 0, I_LIMITE_mA);
  int duty = lroundf(mA / I_MAX_mA * 1023);
  int64_t a = esp_timer_get_time();
  ledcWrite(PIN_LED, duty);
  int64_t b = esp_timer_get_time();
  g_I_mA = mA;
  g_led = (duty > 0);
  return (a + b) / 2;
}

static void encolarEventoLED(int64_t t_us) {   // desde el núcleo del ADC
  Fila f = { t_us, 0.0f, (int16_t)g_I_mA, (uint8_t)(g_led ? 1 : 0), 1 };
  if (xQueueSend(g_cola, &f, 0) != pdTRUE) g_perdidos = g_perdidos + 1;
}

// ---------------- ADC: calibración e interrupciones ----------------
static float raw2mv(float raw) {
  if (raw < 0) raw = 0;
  int r0 = (int)raw;
  if (r0 > 4094) r0 = 4094;
  int v0 = 0, v1 = 0;
  adc_cali_raw_to_voltage(g_cali, r0, &v0);
  adc_cali_raw_to_voltage(g_cali, r0 + 1, &v1);
  return v0 + (v1 - v0) * (raw - r0);
}

static bool IRAM_ATTR cb_trama(adc_continuous_handle_t h, const adc_continuous_evt_data_t *ed, void *u) {
  isr_acum += ed->size / BYTES_RES;
  uint32_t k = isr_k;
  isr_cum[k & RMASK] = isr_acum;
  isr_t[k & RMASK] = esp_timer_get_time();
  isr_k = k + 1;
  return false;
}

static bool IRAM_ATTR cb_desborde(adc_continuous_handle_t h, const adc_continuous_evt_data_t *ed, void *u) {
  isr_desborde = true;
  return false;
}

// Tiempo (µs·1024) de la muestra global n, a partir de la marca de su trama
static uint32_t kk = 0;
static int64_t t_q10(uint32_t n) {
  uint32_t kmax = isr_k;
  if (kmax == 0) return esp_timer_get_time() << 10;
  while (kk + 1 < kmax && (int32_t)(isr_cum[kk & RMASK] - n) <= 0) {
    kk++;
    int32_t dn = isr_cum[kk & RMASK] - isr_cum[(kk - 1) & RMASK];
    int64_t dt = isr_t[kk & RMASK] - isr_t[(kk - 1) & RMASK];
    if (dn > 0 && dt > 0 && dt < 20000) {
      int32_t nuevo = (int32_t)((dt << 10) / dn);
      g_ts_q10 += (nuevo - g_ts_q10) / 16;
    }
  }
  return ((int64_t)isr_t[kk & RMASK] << 10) - (int64_t)(isr_cum[kk & RMASK] - 1 - n) * g_ts_q10;
}

// ---------------- Captura ----------------
static void cerrarBin() {
  if (bin_n > 0 && nbins < MAX_BINS) {
    bins[nbins].t_us = (float)(bin_st_q10 / bin_n) / 1024.0f;
    bins[nbins].raw  = (float)bin_sr / bin_n;
    bins[nbins].n    = bin_n;
    nbins++;
  }
  bin_abierto = false;
}

static void terminarCaptura() {
  if (bin_abierto) cerrarBin();
  int64_t t = aplicarLED(0);
  encolarEventoLED(t);
  cap_estado = CAP_LISTO;
}

static void muestraCaptura(uint32_t n, uint32_t raw) {
  int64_t tq = t_q10(n);
  bool antes = (cap_estado == CAP_OSCURO) || (tq < (cap_t_on << 10));
  if (antes) {
    if ((tq >> 10) >= cap_t_req + OSC_ASENTAR_US) { osc_suma += raw; osc_n++; }
    return;
  }
  int64_t tr = tq - (cap_t_on << 10);               // µs·1024 desde la orden de encendido
  if (tr > (cap_dur_us << 10) || nbins >= MAX_BINS) { terminarCaptura(); return; }
  if (bin_abierto && tr >= bin_fin_q10) cerrarBin();
  if (!bin_abierto) {
    int64_t ancho = (tr < (T_LIN_US << 10)) ? 1 : (int64_t)((float)tr * K_LOG);
    if (ancho < 1) ancho = 1;
    bin_fin_q10 = tr + ancho;
    bin_st_q10 = 0; bin_sr = 0; bin_n = 0;
    bin_abierto = true;
  }
  bin_st_q10 += tr; bin_sr += raw; bin_n++;
}

static void maquinaCaptura(int64_t ahora) {
  if (cap_estado == CAP_PEDIDO) {
    int64_t t = aplicarLED(0);
    encolarEventoLED(t);
    cap_t_req = t;
    osc_suma = 0; osc_n = 0; nbins = 0; bin_abierto = false;
    cap_estado = CAP_OSCURO;
  } else if (cap_estado == CAP_OSCURO && ahora >= cap_t_req + cap_osc_us) {
    cap_t_on = aplicarLED(cap_I);                  // el único encendido de la captura
    encolarEventoLED(cap_t_on);
    cap_estado = CAP_MIDIENDO;
  }
}

// ---------------- Tarea del ADC (núcleo 1) ----------------
static void tareaADC(void *arg) {
  adc_continuous_handle_cfg_t hc = {};
  hc.max_store_buf_size = 16384;
  hc.conv_frame_size = TRAMA_BYTES;
  esp_err_t e = adc_continuous_new_handle(&hc, &g_adc);
  if (e == ESP_OK) {
    adc_digi_pattern_config_t pat = {};
    pat.atten = ADC_ATTEN_DB_12;
    pat.channel = g_canal;
    pat.unit = g_unidad;
    pat.bit_width = SOC_ADC_DIGI_MAX_BITWIDTH;
    adc_continuous_config_t cc = {};
    cc.pattern_num = 1;
    cc.adc_pattern = &pat;
    cc.sample_freq_hz = FS_HZ;
    cc.conv_mode = ADC_CONV_SINGLE_UNIT_1;
    cc.format = ADC_DIGI_OUTPUT_FORMAT_TYPE2;
    e = adc_continuous_config(g_adc, &cc);
  }
  if (e == ESP_OK) {
    adc_continuous_evt_cbs_t cbs = {};
    cbs.on_conv_done = cb_trama;
    cbs.on_pool_ovf = cb_desborde;
    e = adc_continuous_register_event_callbacks(g_adc, &cbs, NULL);
  }
  if (e == ESP_OK) e = adc_continuous_start(g_adc);
  if (e != ESP_OK) {
    Serial.printf("#ERR,no se pudo iniciar el ADC continuo: %s\n", esp_err_to_name(e));
    vTaskDelete(NULL);
  }

  static uint8_t buf[TRAMA_BYTES];
  uint32_t n = 0;                  // índice global de muestra
  uint64_t lento_sr = 0;
  uint32_t lento_n = 0;

  for (;;) {
    if (isr_desborde) {            // el núcleo no alcanzó al DMA: reinicia la cuenta
      adc_continuous_stop(g_adc);
      uint32_t l;
      while (adc_continuous_read(g_adc, buf, TRAMA_BYTES, &l, 0) == ESP_OK) {}
      isr_desborde = false; isr_k = 0; isr_acum = 0; kk = 0; n = 0;
      lento_sr = 0; lento_n = 0;
      g_desbordes = g_desbordes + 1;
      if (cap_estado == CAP_OSCURO || cap_estado == CAP_MIDIENDO || cap_estado == CAP_PEDIDO) {
        encolarEventoLED(aplicarLED(0));
        cap_estado = CAP_ERROR;
      }
      adc_continuous_start(g_adc);
      continue;
    }

    uint32_t len = 0;
    if (adc_continuous_read(g_adc, buf, TRAMA_BYTES, &len, 100) != ESP_OK) continue;
    maquinaCaptura(esp_timer_get_time());
    bool capturando = (cap_estado == CAP_OSCURO || cap_estado == CAP_MIDIENDO);

    for (uint32_t i = 0; i + BYTES_RES <= len; i += BYTES_RES, n++) {
      adc_digi_output_data_t *p = (adc_digi_output_data_t *)&buf[i];
      if (p->type2.channel != (uint32_t)g_canal) continue;   // dato inválido (cuenta para el tiempo)
      uint32_t raw = p->type2.data;

      if (capturando && (cap_estado == CAP_OSCURO || cap_estado == CAP_MIDIENDO))
        muestraCaptura(n, raw);   // puede terminar la captura a mitad de trama

      lento_sr += raw;
      lento_n++;
      if (lento_n >= g_nprom) {
        int64_t tc = (t_q10(n) - (int64_t)(lento_n - 1) * g_ts_q10 / 2) >> 10;
        Fila f = { tc, (float)lento_sr / lento_n, (int16_t)g_I_mA, (uint8_t)(g_led ? 1 : 0), 0 };
        if (xQueueSend(g_cola, &f, 0) != pdTRUE) g_perdidos = g_perdidos + 1;
        lento_sr = 0;
        lento_n = 0;
      }
    }
  }
}

// ---------------- Tarea de comunicaciones (núcleo 0) ----------------
static void imprimirCfg() {
  Serial.printf("#CFG,fotodiodo_plot4,fs_Hz=%.1f,prom_us=%.0f,I_mA=%d,led=%d,ocupado=%d\n",
                1024.0e6 / g_ts_q10, (double)g_nprom * g_ts_q10 / 1024.0, g_I_mA, g_led ? 1 : 0,
                cap_estado != CAP_LIBRE ? 1 : 0);
}

static void imprimirCaptura() {
  float osc_mv = osc_n ? raw2mv((float)osc_suma / osc_n) : 0.0f;
  Serial.printf("#OJIP_INI,%d,%ld,%.1f,%.2f,%lu,%d,%.3f\n", cap_I, (long)(cap_dur_us / 1000),
                1024.0e6 / g_ts_q10, osc_mv, (unsigned long)osc_n, nbins, cap_t_on / 1000.0);
  for (int i = 0; i < nbins; i++)
    Serial.printf("O,%.2f,%.2f,%u\n", bins[i].t_us, raw2mv(bins[i].raw), (unsigned)bins[i].n);
  Serial.printf("#OJIP_FIN,%d\n", nbins);
}

static void procesarComando(char *s) {
  while (*s == ' ' || *s == '\t') s++;
  int l = strlen(s);
  while (l > 0 && (s[l - 1] == ' ' || s[l - 1] == '\t')) s[--l] = 0;
  if (!l) return;
  bool ocupado = (cap_estado != CAP_LIBRE);

  if (s[0] == '?') { imprimirCfg(); return; }

  if (isdigit((unsigned char)s[0]) || s[0] == '-') {          // corriente en mA
    if (ocupado) { Serial.println("#OCUPADO,captura OJIP en curso"); return; }
    int64_t t = aplicarLED(atoi(s));
    Serial.printf("#LED,%.3f,%d,%d\n", t / 1000.0, g_led ? 1 : 0, g_I_mA);
    return;
  }

  if (strncasecmp(s, "OJIP", 4) == 0) {
    int I = 0, dur = 0, osc = 50;
    int c = sscanf(s + 4, " , %d , %d , %d", &I, &dur, &osc);
    if (c < 2 || I < 1 || I > I_LIMITE_mA || dur < 1 || dur > DUR_MAX_MS || osc < 5 || osc > 60000) {
      Serial.printf("#ERR,uso: OJIP,<mA 1-%d>,<ms 1-%d>[,<oscuro ms 5-60000>]\n", I_LIMITE_mA, DUR_MAX_MS);
      return;
    }
    if (ocupado) { Serial.println("#OCUPADO,captura OJIP en curso"); return; }
    cap_I = I; cap_dur_us = (int64_t)dur * 1000; cap_osc_us = (int64_t)osc * 1000;
    Serial.printf("#OJIP_PEDIDO,%d,%d,%d\n", I, dur, osc);
    cap_estado = CAP_PEDIDO;
    return;
  }

  if (strncasecmp(s, "PROM", 4) == 0) {
    long us = 0;
    if (sscanf(s + 4, " , %ld", &us) != 1 || us < 100 || us > 1000000) {
      Serial.println("#ERR,uso: PROM,<us 100-1000000>");
      return;
    }
    uint32_t np = (uint32_t)lround(us * 1024.0 / g_ts_q10);
    g_nprom = np < 1 ? 1 : np;
    imprimirCfg();
    return;
  }

  Serial.printf("#ERR,comando no reconocido: %s\n", s);
}

static void tareaCom(void *arg) {
  char linea[64];
  int nl = 0;
  uint32_t perd_imp = 0, desb_imp = 0;
  int64_t t_cfg = esp_timer_get_time();
  Fila f;
  for (;;) {
    while (Serial.available()) {
      char c = Serial.read();
      if (c == '\n' || c == '\r') { linea[nl] = 0; if (nl) procesarComando(linea); nl = 0; }
      else if (nl < (int)sizeof(linea) - 1) linea[nl++] = c;
    }
    int k = 0;
    while (k < 64 && xQueueReceive(g_cola, &f, k ? 0 : pdMS_TO_TICKS(2)) == pdTRUE) {
      if (f.tipo == 1) Serial.printf("#LED,%.3f,%d,%d\n", f.t_us / 1000.0, f.led, f.I);
      else Serial.printf("%.3f,%.0f,%d,%d\n", f.t_us / 1000.0, raw2mv(f.raw), f.led, f.I);
      k++;
    }
    if (cap_estado == CAP_LISTO) { imprimirCaptura(); cap_estado = CAP_LIBRE; }
    if (cap_estado == CAP_ERROR) {
      Serial.println("#ERR,captura abortada: el ADC se desbordó");
      cap_estado = CAP_LIBRE;
    }
    if (g_perdidos != perd_imp) { perd_imp = g_perdidos; Serial.printf("#PERDIDOS,%lu\n", (unsigned long)perd_imp); }
    if (g_desbordes != desb_imp) { desb_imp = g_desbordes; Serial.printf("#DESBORDES,%lu\n", (unsigned long)desb_imp); }
    if (esp_timer_get_time() - t_cfg > 5000000) { t_cfg = esp_timer_get_time(); imprimirCfg(); }
  }
}

// ---------------- Arduino ----------------
void setup() {
  Serial.begin(BAUDIOS);
  ledcAttach(PIN_LED, 20000, 10);
  aplicarLED(I_INICIAL_mA);
  delay(200);
  Serial.println("#INICIO,fotodiodo_plot4");
  Serial.println("#COLUMNAS,t_ms,mV,led,I_mA");

  if (adc_continuous_io_to_channel(PIN_PD, &g_unidad, &g_canal) != ESP_OK) {
    Serial.println("#ERR,PIN_PD no es una entrada del ADC");
    return;
  }
  adc_cali_curve_fitting_config_t cc = {};
  cc.unit_id = g_unidad;
  cc.chan = g_canal;
  cc.atten = ADC_ATTEN_DB_12;
  cc.bitwidth = ADC_BITWIDTH_DEFAULT;
  if (adc_cali_create_scheme_curve_fitting(&cc, &g_cali) != ESP_OK) {
    Serial.println("#ERR,no se pudo crear la calibración del ADC");
    return;
  }
  g_nprom = (uint32_t)lround(PROM_US_INICIAL * 1024.0 / g_ts_q10);
  g_cola = xQueueCreate(512, sizeof(Fila));

  xTaskCreatePinnedToCore(tareaADC, "adc", 6144, NULL, 20, NULL, 1);
  xTaskCreatePinnedToCore(tareaCom, "com", 6144, NULL, 5, NULL, 0);
  imprimirCfg();
}

void loop() {
  vTaskDelete(NULL);   // núcleo 1 libre para el ADC
}
