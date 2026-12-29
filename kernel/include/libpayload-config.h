#ifndef __LIBPAYLOAD_CONFIG_H
#define __LIBPAYLOAD_CONFIG_H

/*
 * UltraDesktop OSL-конфигурация libpayload USB-стека.
 * Оригинальный <kconfig.h> (CONFIG(x)) работает поверх этих значений:
 * включён только xHCI HCD + ядро + хабы + HID/MSC классы.
 * PCI-скан libpayload выключен: контроллеры находит наш drvm,
 * инициализацию запускает glue через usb_add_mmio_hc().
 */
#define CONFIG_LP_ARCH_X86 1
#define CONFIG_LP_USB_XHCI 1
#define CONFIG_LP_USB_HID 1
#define CONFIG_LP_USB_MSC 1
#define CONFIG_LP_USB_HUB 1

#define CONFIG_LP_USB_PCI 0
#define CONFIG_LP_USB_UHCI 0
#define CONFIG_LP_USB_OHCI 0
#define CONFIG_LP_USB_EHCI 0
#define CONFIG_LP_USB_DWC2 0
#define CONFIG_LP_USB_XHCI_MTK_QUIRK 0

#endif
