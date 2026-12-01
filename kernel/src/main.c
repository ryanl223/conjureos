#include "arch/gdt.h"
#include "block/block.h"
#include "boot.h"
#include "cpu.h"
#include "fbcon.h"
#include "font.h"
#include "gfx.h"
#include "idt.h"
#include "lib.h"
#include "linux/process.h"
#include "linux/store.h"
#include "linux/vfs.h"
#include "mm.h"
#include "net/nic.h"
#include "pci.h"
#include "python.h"
#include "rtc.h"
#include "serial.h"
#include "time.h"
#include "usb/xhci.h"

void kmain(void) {
    serial_init();
    boot_init();
    cpu_enable_fpu();
    fbcon_init(boot_fb);
    for (unsigned i = 0; i < boot_file_count(); i++)
        if (strcmp(boot_file_path(i), "/boot/font.bin") == 0) {
            uint64_t size;
            const void *data = boot_file_data(i, &size);
            font_load(data, size);
        }
    kprintf("ConjureOS: booting\n");
    if (boot_fb) kprintf("fb: %lux%lu, %u bpp\n", boot_fb->width, boot_fb->height, boot_fb->bpp);

    gdt_init();
    idt_init();
    time_init();
    rtc_init();
    mm_init();
    vfs_init();
    linux_init();
    pci_init();
    virtio_blk_init();
    store_init();

    int usb_controllers = 0;
    for (int i = 0; i < pci_count(); i++) {
        const pci_dev_t *d = pci_get(i);
        if (d->class == 0x0c && d->subclass == 0x03 && d->prog_if == 0x30 && xhci_init(d)) usb_controllers++;
    }
    if (!usb_controllers) kprintf("usb: no xHCI controller came up\n");
    if (!nic_init()) kprintf("net: no supported network card\n");
    if (!gfx_init(boot_fb)) kprintf("gfx: no usable framebuffer, graphics are off\n");
    kputc('\n');

    // From here on the system is a Python prompt.
    python_main();
}
