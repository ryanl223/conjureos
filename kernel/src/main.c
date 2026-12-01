#include "boot.h"
#include "fbcon.h"
#include "game/ember.h"
#include "gfx.h"
#include "idt.h"
#include "input.h"
#include "io.h"
#include "lib.h"
#include "mm.h"
#include "pci.h"
#include "serial.h"
#include "time.h"
#include "usb/xhci.h"

void kmain(void) {
    serial_init();
    boot_init();
    fbcon_init(boot_fb);
    kprintf("ConjureOS: booting\n");
    if (boot_fb) kprintf("fb: %lux%lu, %u bpp\n", boot_fb->width, boot_fb->height, boot_fb->bpp);

    idt_init();
    time_init();
    mm_init();
    pci_init();

    int usb_controllers = 0;
    for (int i = 0; i < pci_count(); i++) {
        const pci_dev_t *d = pci_get(i);
        if (d->class == 0x0c && d->subclass == 0x03 && d->prog_if == 0x30 && xhci_init(d)) usb_controllers++;
    }
    if (!usb_controllers) kprintf("usb: no xHCI controller came up\n");

    // The console echoes what is typed, which doubles as a keyboard test,
    // and Enter starts the game.
    bool can_play = gfx_init(boot_fb);
    kprintf("\nReady. Keys typed on a USB keyboard are echoed here.%s\nconjure> ", can_play ? " Press Enter to play Ember." : "");
    for (;;) {
        xhci_poll();
        key_event_t ev;
        while (input_pop(&ev)) {
            if (!ev.pressed) continue;
            if (ev.key == KEY_ENTER && can_play) {
                fbcon_show(false);
                ember_run();
                fbcon_show(true);
                kprintf("\nconjure> ");
                continue;
            }
            char c = input_ascii(ev.key);
            if (c == '\n') kprintf("\nconjure> ");
            else if (c) kputc(c);
        }
        cpu_pause();
    }
}
