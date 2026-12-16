/* axboot UEFI bootloader entry: orchestrate GOP -> ACPI -> file -> ELF ->
   bootinfo/mmap -> page tables -> ExitBootServices -> 64-bit kernel jump.
   Uses UEFI protocols only for loading; no storage drivers of our own. */

#include "bootloader.h"

static struct boot_ctx g_ctx;

static inline void port_out8(UINT16 port, UINT8 val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline UINT8 port_in8(UINT16 port)
{
    UINT8 v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static void serial_init(void)
{
    port_out8(0x3F8 + 1, 0x00);
    port_out8(0x3F8 + 3, 0x80);
    port_out8(0x3F8 + 0, 0x03);
    port_out8(0x3F8 + 1, 0x00);
    port_out8(0x3F8 + 3, 0x03);
    port_out8(0x3F8 + 2, 0xC7);
    port_out8(0x3F8 + 4, 0x0B);
}

static void serial_putc(char c)
{
    if (c == '\n')
        serial_putc('\r');
    while (!(port_in8(0x3F8 + 5) & 0x20))
        ;
    port_out8(0x3F8, (UINT8)c);
}

/* ASCII -> serial COM1 only (no ConOut: keep pre-EBS output on the one
   path QEMU always wires to stdio). */
void bl_print(const char *s)
{
    for (const char *p = s; *p; p++)
        serial_putc(*p);
}

static const char HEXDIG[] = "0123456789ABCDEF";

void bl_print_hex(UINT64 v)
{
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; i++)
        buf[2 + i] = HEXDIG[(v >> (60 - i * 4)) & 0xF];
    buf[18] = 0;
    bl_print(buf);
}

void bl_fatal(const char *msg)
{
    bl_print("axboot FATAL: ");
    bl_print(msg);
    bl_print("\n");
}

static void print_dec(UINT64 v)
{
    char buf[24];
    int i = 0;
    if (v == 0)
    {
        bl_print("0");
        return;
    }
    while (v > 0 && i < 20)
    {
        buf[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    for (int j = i - 1; j >= 0; j--)
    {
        char c[2] = { buf[j], 0 };
        bl_print(c);
    }
}

/* Top (exclusive) physical address the loader identity map must cover.
   A preliminary GetMemoryMap scan (buffer freed immediately; the final map
   in mmap_build is unaffected) finds the end of the highest RAM-like
   descriptor, so machines with more RAM than the old fixed 8 GiB coverage
   (e.g. 16 GB + the above-4 GiB hole, top ~0x440000000) are fully mapped
   instead of faulting when early code touches a high frame via the
   identity map. The GOP framebuffer is included too, as before, since it
   can sit above RAM. Floors: never below 16 GiB -- mapping address space
   with no RAM behind it is harmless, and the floor keeps the guarantee
   even if the preliminary scan fails or misses an unusual descriptor
   type. Best effort only: any failure falls back to those floors. */
static UINT64
identity_top(struct boot_ctx *ctx)
{
    UINT64 top = 0x400000000ULL; /* 16 GiB floor */
    EFI_STATUS status;
    UINTN map_size = 0;
    UINTN key = 0;
    UINTN desc_size = 0;
    UINT32 desc_ver = 0;
    EFI_MEMORY_DESCRIPTOR *map = NULL;

    if (ctx->fb_valid)
    {
        UINT64 fb_end = ctx->fb_addr +
            (UINT64)ctx->fb_height * (UINT64)ctx->fb_pitch;
        if (fb_end > top)
            top = fb_end;
    }

    status = ctx->bs->GetMemoryMap(&map_size, NULL, &key, &desc_size,
                                   &desc_ver);
    if (status != EFI_BUFFER_TOO_SMALL || desc_size == 0)
        return top;
    map_size += 8 * desc_size + 4096;
    status = ctx->bs->AllocatePool(EfiLoaderData, map_size, (void **)&map);
    if (EFI_ERROR(status))
        return top;
    status = ctx->bs->GetMemoryMap(&map_size, map, &key, &desc_size,
                                   &desc_ver);
    if (!EFI_ERROR(status) && desc_size >= sizeof(EFI_MEMORY_DESCRIPTOR))
    {
        UINTN n = map_size / desc_size;
        for (UINTN i = 0; i < n; i++)
        {
            EFI_MEMORY_DESCRIPTOR *d =
                (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)map + i * desc_size);
            UINT64 end;
            switch (d->Type)
            {
            case EfiConventionalMemory:
            case EfiLoaderCode:
            case EfiLoaderData:
            case EfiBootServicesCode:
            case EfiBootServicesData:
            case EfiRuntimeServicesCode:
            case EfiRuntimeServicesData:
            case EfiACPIReclaimMemory:
            case EfiACPIMemoryNVS:
            case EfiPersistentMemory:
                break;
            default:
                continue; /* MMIO/reserved/unusable: not RAM the PMM hands out */
            }
            end = d->PhysicalStart + d->NumberOfPages * 4096ULL;
            if (end > d->PhysicalStart && end > top)
                top = end;
        }
    }
    ctx->bs->FreePool(map);
    return top;
}

EFI_STATUS
efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)
{
    EFI_STATUS status;
    struct boot_ctx *ctx = &g_ctx;
    struct axboot_info *info;
    EFI_PHYSICAL_ADDRESS addr;
    UINTN pages;

    InitializeLib(ImageHandle, SystemTable);
    serial_init();

    ctx->image = ImageHandle;
    ctx->st = SystemTable;
    ctx->bs = SystemTable->BootServices;

    /* Avoid a firmware watchdog reset while we load the kernel. */
    ctx->bs->SetWatchdogTimer(0, 0, 0, NULL);

    bl_print("axboot: axiomeOS UEFI bootloader (axboot v1)\n");

    /* 1. Framebuffer (GOP). Non-fatal: the kernel boots text-only without
       it, but normally OVMF always provides a GOP mode. */
    status = gop_setup(ctx);
    if (EFI_ERROR(status) || !ctx->fb_valid)
        bl_print("axboot: no GOP framebuffer, continuing text-only\n");
    else
    {
        bl_print("axboot: GOP ");
        print_dec(ctx->fb_width);
        bl_print("x");
        print_dec(ctx->fb_height);
        bl_print(" pitch=");
        print_dec(ctx->fb_pitch);
        bl_print(" fb=");
        bl_print_hex(ctx->fb_addr);
        bl_print("\n");
    }

    /* 2. Splash config + boot splash (GOP is live now).  The config also
       carries the kernel command line (debug mode etc.). */
    axboot_config_load(ctx);

    /* Show splash first, then wait window on top of it. */
    splash_show(ctx);

    /* 2a. Wait window: if user presses any key, enable debug=1. */
    if (splash_wait_for_shift(ctx)) {
        /* Replace or append debug=1 in cmdline.  We scan for "debug=" and
           replace its value; if not found, append " debug=1". */
        CHAR8 *p = (CHAR8 *)ctx->cmdline;
        CHAR8 *debug_pos = NULL;
        while (*p) {
            if (p[0] == 'd' && p[1] == 'e' && p[2] == 'b' && p[3] == 'u' &&
                p[4] == 'g' && p[5] == '=') {
                debug_pos = p + 6;  /* points at value after "debug=" */
                break;
            }
            p++;
        }
        if (debug_pos) {
            /* Replace value with '1' */
            *debug_pos = '1';
        } else {
            /* Append " debug=1" */
            UINTN n = 0;
            while (ctx->cmdline[n] && n < sizeof(ctx->cmdline) - 1)
                n++;
            if (n + 9 < sizeof(ctx->cmdline)) {
                ctx->cmdline[n++] = ' ';
                const char *add = "debug=1";
                while (*add && n < sizeof(ctx->cmdline) - 1)
                    ctx->cmdline[n++] = *add++;
                ctx->cmdline[n] = 0;
            }
        }
        bl_print("axboot: key pressed, debug=1 enabled\n");
    }

    /* 3. ACPI RSDP / SMBIOS via the configuration table. */
    acpi_find(ctx);
    splash_set_progress(ctx, 80);
    bl_print("axboot: ACPI RSDP=");
    bl_print_hex(ctx->acpi_rsdp);
    bl_print(" SMBIOS=");
    bl_print_hex(ctx->smbios);
    bl_print("\n");

    /* 4. Load \kernel.elf from our own ESP. */
    status = fs_load_kernel(ctx);
    if (EFI_ERROR(status))
    {
        bl_fatal("cannot load \\kernel.elf from ESP");
        return status;
    }
    splash_set_progress(ctx, 140);
    bl_print("axboot: kernel.elf bytes=");
    print_dec(ctx->file_size);
    bl_print("\n");

    /* 5. Place PT_LOAD segments at p_paddr. */
    status = elf_load(ctx);
    if (EFI_ERROR(status))
    {
        bl_fatal("ELF load failed");
        return status;
    }
    splash_set_progress(ctx, 170);
    /* The staging file buffer is no longer needed; free it before the
       final GetMemoryMap so the EBS key stays valid. */
    ctx->bs->FreePool(ctx->file_data);
    ctx->file_data = NULL;
    splash_set_progress(ctx, 190);

    bl_print("axboot: kernel entry=");
    bl_print_hex(ctx->kern_entry);
    bl_print(" phys=");
    bl_print_hex(ctx->kern_phys);
    bl_print(" size=");
    bl_print_hex(ctx->kern_size);
    bl_print("\n");

    /* 6. Reserve the fixed bootinfo region. */
    addr = (EFI_PHYSICAL_ADDRESS)AXBOOT_INFO_PHYS;
    status = ctx->bs->AllocatePages(AllocateAddress, EfiLoaderData,
                                    BOOTINFO_PAGES, &addr);
    if (EFI_ERROR(status))
    {
        bl_print("axboot FATAL: cannot reserve bootinfo at ");
        bl_print_hex((UINT64)AXBOOT_INFO_PHYS);
        bl_print("\n");
        return status;
    }
    ctx->info_phys = (UINT64)addr;
    ctx->info_pages = BOOTINFO_PAGES;
    info = (struct axboot_info *)(UINTN)addr;

    /* 7. Loader page tables + handoff stack, allocated here so the final
       memory map already contains them. Page count covers PML4 + PDPT_lo
       + one PD per identity GiB + PDPT_hi + PD_kern. */
    {
        /* Identity coverage reaches the top of RAM (and the framebuffer,
           see identity_top). One 1 GiB PD per GiB covered, plus PML4 +
           PDPT_lo + PDPT_hi + PD_kern. The single identity PDPT (behind
           PML4[0]) holds 512 entries, so coverage caps at 512 GiB --
           above any realistic RAM top -- instead of the old arbitrary
           64-page/60 GiB clamp that also silently truncated coverage
           (and the old 12-page minimum that fixed coverage at 8 GiB,
           below a 16 GB machine's RAM top). */
        UINT64 hi = identity_top(ctx);
        UINT64 n_pd = (hi + 0x3FFFFFFFULL) >> 30;
        if (n_pd < 16)
            n_pd = 16; /* matches the 16 GiB floor in identity_top */
        if (n_pd > 512)
            n_pd = 512;
        pages = 4 + (UINTN)n_pd;
        bl_print("axboot: identity map top=");
        bl_print_hex(hi);
        bl_print(" tables pages=");
        print_dec(pages);
        bl_print("\n");
    }
    addr = 0; /* AllocateAnyPages ignores the input, but be explicit. */
    status = ctx->bs->AllocatePages(AllocateAnyPages, EfiLoaderData,
                                    pages, &addr);
    if (EFI_ERROR(status))
    {
        bl_fatal("cannot allocate page tables");
        return status;
    }
    ctx->tables_phys = (UINT64)addr;
    ctx->tables_pages = pages;

    pages = HANDOFF_STACK_PAGES;
    addr = 0;
    status = ctx->bs->AllocatePages(AllocateAnyPages, EfiLoaderData,
                                    pages, &addr);
    if (EFI_ERROR(status))
    {
        bl_fatal("cannot allocate handoff stack");
        return status;
    }
    ctx->stack_phys = (UINT64)addr;
    ctx->stack_pages = pages;

    /* 8. Final memory map + axboot_info fill. */
    status = mmap_build(ctx, info);
    if (EFI_ERROR(status))
    {
        bl_fatal("memory map build failed");
        return status;
    }
    bl_print("axboot: mmap entries=");
    print_dec(info->mmap_count);
    bl_print(" bootinfo=");
    bl_print_hex((UINT64)(UINTN)info);
    bl_print("\n");
    splash_set_progress(ctx, 220);

    /* 9. Page tables (pure stores into already-allocated pages; the EBS
       key stays valid). */
    status = boot_tables_build(ctx);
    if (EFI_ERROR(status))
    {
        bl_fatal("page table build failed");
        return status;
    }
    splash_set_progress(ctx, 250);

    /* 10. Point of no return. On failure the firmware map changed
       under us: rebuild it fully (mmap_build re-derives entries and
       reservations from the fresh map and returns the new key)
       before retrying. The old retry re-fetched only the key into
       the same buffer while the kernel still received the FIRST
       fetch's entry count/contents - a changed map could desync
       count vs contents handed to the kernel PMM. */
    for (int attempt = 0; attempt < 3; attempt++)
    {
        status = ctx->bs->ExitBootServices(ImageHandle, ctx->memmap_key);
        if (!EFI_ERROR(status))
            break;
        if (attempt == 2)
            break;
        if (ctx->memmap)
        {
            ctx->bs->FreePool(ctx->memmap);
            ctx->memmap = 0;
        }
        status = mmap_build(ctx, info);
        if (EFI_ERROR(status))
            break;
        /* mmap_build may have called boot services (allocations);
           the key it captured is current, so EBS is retried next
           iteration without further prints/allocations in between
           beyond the call itself. */
    }
    if (EFI_ERROR(status))
    {
        bl_fatal("ExitBootServices failed");
        return status;
    }

    /* 11. 64-bit handoff. No boot-services calls beyond this point
       (serial port writes are direct hardware and still work). */
    boot_handoff(ctx->kern_entry, (UINT64)(UINTN)info,
                 ctx->stack_phys + ctx->stack_pages * 4096ULL,
                 ctx->tables_phys);

    /* Unreachable. */
    for (;;)
        __asm__ volatile("hlt");
}
