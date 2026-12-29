#ifndef DRV_XHCI_H
#define DRV_XHCI_H

/* Регистрация xHCI-драйвера в drvm и запуск обслуживающего потока.
   Вызывать после inout_init() (поток регистрирует HID-устройства). */
void xhci_driver_register(void);

#endif
