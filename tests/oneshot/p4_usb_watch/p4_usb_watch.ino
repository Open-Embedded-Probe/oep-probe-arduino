// The released firmware with one interface more, which stops its USB device in one of the ways the firmware's watch
// looks for (OepUsbWatch.h), a moment after the answer is out: for test_p4_usb_watch.py only.
#include <OepFirmware.h>
#include <OepSimpleInterface.h>
#include <soc/usb_dwc_struct.h>

static volatile uint8_t fault = 0;
static uint32_t faultMs = 0;

oep::Result stop(oep::Args &in, oep::Reply &out) {
  fault = in.u8();   // 1 the interrupt, 2 the task, 3 the controller's DMA (endpoint 0 answers nothing)
  faultMs = millis();
  return out.done();
}

oep::SimpleInterface usbFault("io.github.open-embedded-probe.usb-fault", 1);

void setup() {
  usbFault.op(0x10, "stop", {{"what", oep::u8}}, {}, stop);
  oep::firmware.add(usbFault);
  oep::firmware.begin();
}

void loop() {
  oep::firmware.loop();
  if (!fault || millis() - faultMs < 200) return;
  if (fault == 1) USB_DWC_HS.gahbcfg_reg.glbllntrmsk = 0;
  if (fault == 2) vTaskSuspend(xTaskGetHandle("espusb-device"));
  if (fault == 3) USB_DWC_HS.gahbcfg_reg.dmaen = 0;
  fault = 0;
}
