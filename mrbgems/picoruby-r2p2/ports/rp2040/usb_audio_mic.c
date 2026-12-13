/*
 * R2P2_USB_MIC: the board is also a USB microphone (UAC2, mono, 16 bit,
 * 16 kHz). The sound is whatever is on GPIO27 (ADC1, J1 "27"): a microphone
 * amplifier whose output rests at half the supply.
 *
 * The ADC free-runs at the sample rate while the host has the streaming
 * interface open, and its interrupt puts samples in a ring. TinyUSB asks for
 * one packet per 1 ms frame from the USB pump, which runs at interrupt level,
 * so the stream does not depend on what Ruby is doing.
 */
#if defined(R2P2_USB_MIC)

#include <string.h>

#include "hardware/adc.h"
#include "hardware/irq.h"
#include "pico/stdlib.h"
#include "tusb.h"

#define MIC_GPIO         27
#define MIC_ADC_INPUT    1
#define MIC_RATE         CFG_TUD_AUDIO_FUNC_1_SAMPLE_RATE
#define MIC_PER_FRAME    (MIC_RATE / 1000)

#define RING_SIZE        256   /* 16 ms; a power of two */
static volatile uint16_t ring[RING_SIZE];
static volatile uint32_t ring_head;   /* written by the ADC interrupt */
static uint32_t ring_tail;            /* read by the USB pump */
static bool running;

/* The amplifier's resting level, followed slowly so that it is taken out of
 * the signal. In ADC counts times 256. */
static int32_t rest = 2048 << 8;
static int16_t last_sample;

static uint8_t clk_valid = 1;
static uint32_t sample_rate = MIC_RATE;
static bool mute[2];
static int16_t volume[2];

static void
mic_adc_irq(void)
{
  while (!adc_fifo_is_empty()) {
    ring[ring_head & (RING_SIZE - 1)] = adc_fifo_get() & 0x0fff;
    ring_head++;
  }
}

static void
mic_start(void)
{
  if (running) return;
  adc_init();
  adc_gpio_init(MIC_GPIO);
  adc_select_input(MIC_ADC_INPUT);
  adc_fifo_setup(true, false, 1, false, false);
  adc_set_clkdiv(48000000.0f / (float)MIC_RATE - 1.0f);
  ring_head = 0;
  ring_tail = 0;
  irq_set_exclusive_handler(ADC_IRQ_FIFO, mic_adc_irq);
  adc_irq_set_enabled(true);
  irq_set_enabled(ADC_IRQ_FIFO, true);
  adc_run(true);
  running = true;
}

static void
mic_stop(void)
{
  if (!running) return;
  adc_run(false);
  irq_set_enabled(ADC_IRQ_FIFO, false);
  adc_irq_set_enabled(false);
  irq_remove_handler(ADC_IRQ_FIFO, mic_adc_irq);
  adc_fifo_drain();
  running = false;
}

bool
tud_audio_set_itf_cb(uint8_t rhport, tusb_control_request_t const *p_request)
{
  (void)rhport;
  uint8_t alt = TU_U16_LOW(p_request->wValue);
  if (alt == 0) mic_stop(); else mic_start();
  return true;
}

bool
tud_audio_set_itf_close_EP_cb(uint8_t rhport, tusb_control_request_t const *p_request)
{
  (void)rhport;
  (void)p_request;
  mic_stop();
  return true;
}

/* One packet. The ADC's clock and the host's are not the same one, so a
 * frame takes one sample more or fewer when the ring runs ahead or behind. */
bool
tud_audio_tx_done_pre_load_cb(uint8_t rhport, uint8_t func_id, uint8_t ep_in, uint8_t cur_alt_setting)
{
  (void)rhport;
  (void)func_id;
  (void)ep_in;
  (void)cur_alt_setting;
  int16_t packet[MIC_PER_FRAME + 1];
  uint32_t waiting = ring_head - ring_tail;
  if (RING_SIZE <= waiting) {   /* overrun: keep the newest */
    ring_tail = ring_head - RING_SIZE / 2;
    waiting = RING_SIZE / 2;
  }
  uint32_t count = MIC_PER_FRAME;
  if (MIC_PER_FRAME * 3 < waiting) count = MIC_PER_FRAME + 1;
  else if (waiting < MIC_PER_FRAME) count = MIC_PER_FRAME - 1;

  for (uint32_t i = 0; i < count; i++) {
    if (ring_tail != ring_head) {
      int32_t raw = ring[ring_tail & (RING_SIZE - 1)];
      ring_tail++;
      rest += ((raw << 8) - rest) >> 10;
      int32_t value = ((raw << 8) - rest) >> 4;   /* 12 bit to 16 bit */
      if (value > 32767) value = 32767;
      if (value < -32768) value = -32768;
      last_sample = (int16_t)value;
    }
    packet[i] = mute[0] ? 0 : last_sample;
  }
  tud_audio_write(packet, (uint16_t)(count * sizeof(int16_t)));
  return true;
}

bool
tud_audio_tx_done_post_load_cb(uint8_t rhport, uint16_t n_bytes_copied, uint8_t func_id, uint8_t ep_in, uint8_t cur_alt_setting)
{
  (void)rhport;
  (void)n_bytes_copied;
  (void)func_id;
  (void)ep_in;
  (void)cur_alt_setting;
  return true;
}

bool
tud_audio_set_req_ep_cb(uint8_t rhport, tusb_control_request_t const *p_request, uint8_t *pBuff)
{
  (void)rhport;
  (void)p_request;
  (void)pBuff;
  return false;
}

bool
tud_audio_set_req_itf_cb(uint8_t rhport, tusb_control_request_t const *p_request, uint8_t *pBuff)
{
  (void)rhport;
  (void)p_request;
  (void)pBuff;
  return false;
}

/* Entity 2 is the feature unit (mute and volume). */
bool
tud_audio_set_req_entity_cb(uint8_t rhport, tusb_control_request_t const *p_request, uint8_t *pBuff)
{
  (void)rhport;
  uint8_t channel = TU_U16_LOW(p_request->wValue);
  uint8_t control = TU_U16_HIGH(p_request->wValue);
  uint8_t entity = TU_U16_HIGH(p_request->wIndex);
  TU_VERIFY(p_request->bRequest == AUDIO_CS_REQ_CUR);
  if (entity != 2 || 1 < channel) return false;
  if (control == AUDIO_FU_CTRL_MUTE) {
    TU_VERIFY(p_request->wLength == sizeof(audio_control_cur_1_t));
    mute[channel] = ((audio_control_cur_1_t *)pBuff)->bCur;
    return true;
  }
  if (control == AUDIO_FU_CTRL_VOLUME) {
    TU_VERIFY(p_request->wLength == sizeof(audio_control_cur_2_t));
    volume[channel] = ((audio_control_cur_2_t *)pBuff)->bCur;
    return true;
  }
  return false;
}

bool
tud_audio_get_req_ep_cb(uint8_t rhport, tusb_control_request_t const *p_request)
{
  (void)rhport;
  (void)p_request;
  return false;
}

bool
tud_audio_get_req_itf_cb(uint8_t rhport, tusb_control_request_t const *p_request)
{
  (void)rhport;
  (void)p_request;
  return false;
}

/* Entity 1 is the input terminal, 2 the feature unit, 4 the clock source. */
bool
tud_audio_get_req_entity_cb(uint8_t rhport, tusb_control_request_t const *p_request)
{
  uint8_t channel = TU_U16_LOW(p_request->wValue);
  uint8_t control = TU_U16_HIGH(p_request->wValue);
  uint8_t entity = TU_U16_HIGH(p_request->wIndex);

  if (entity == 1 && control == AUDIO_TE_CTRL_CONNECTOR) {
    audio_desc_channel_cluster_t cluster;
    cluster.bNrChannels = 1;
    cluster.bmChannelConfig = (audio_channel_config_t)0;
    cluster.iChannelNames = 0;
    return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, (void *)&cluster, sizeof(cluster));
  }

  if (entity == 2 && channel <= 1) {
    if (control == AUDIO_FU_CTRL_MUTE) {
      return tud_control_xfer(rhport, p_request, &mute[channel], 1);
    }
    if (control == AUDIO_FU_CTRL_VOLUME) {
      if (p_request->bRequest == AUDIO_CS_REQ_CUR) {
        return tud_control_xfer(rhport, p_request, &volume[channel], sizeof(volume[channel]));
      }
      if (p_request->bRequest == AUDIO_CS_REQ_RANGE) {
        audio_control_range_2_n_t(1) range;
        range.wNumSubRanges = 1;
        range.subrange[0].bMin = -90;
        range.subrange[0].bMax = 90;
        range.subrange[0].bRes = 1;
        return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, (void *)&range, sizeof(range));
      }
    }
    return false;
  }

  if (entity == 4) {
    if (control == AUDIO_CS_CTRL_SAM_FREQ) {
      if (p_request->bRequest == AUDIO_CS_REQ_CUR) {
        return tud_control_xfer(rhport, p_request, &sample_rate, sizeof(sample_rate));
      }
      if (p_request->bRequest == AUDIO_CS_REQ_RANGE) {
        audio_control_range_4_n_t(1) range;
        range.wNumSubRanges = 1;
        range.subrange[0].bMin = MIC_RATE;
        range.subrange[0].bMax = MIC_RATE;
        range.subrange[0].bRes = 0;
        return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, (void *)&range, sizeof(range));
      }
    }
    if (control == AUDIO_CS_CTRL_CLK_VALID) {
      return tud_control_xfer(rhport, p_request, &clk_valid, sizeof(clk_valid));
    }
  }
  return false;
}

#endif /* R2P2_USB_MIC */
