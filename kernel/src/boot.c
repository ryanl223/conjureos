#include "boot.h"

__attribute__((used, section(".limine_requests")))
static volatile uint64_t base_revision[] = LIMINE_BASE_REVISION(6);

__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID, .revision = 0,
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST_ID, .revision = 0,
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST_ID, .revision = 0,
};

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t requests_start[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t requests_end[] = LIMINE_REQUESTS_END_MARKER;

struct limine_framebuffer *boot_fb;
struct limine_memmap_response *boot_memmap;
uint64_t hhdm_offset;

void boot_init(void) {
    if (!LIMINE_BASE_REVISION_SUPPORTED(base_revision))
        panic("bootloader does not support Limine base revision 6");
    if (!memmap_request.response || !hhdm_request.response)
        panic("bootloader gave no memory map");
    boot_memmap = memmap_request.response;
    hhdm_offset = hhdm_request.response->offset;
    if (framebuffer_request.response && framebuffer_request.response->framebuffer_count > 0)
        boot_fb = framebuffer_request.response->framebuffers[0];
}
