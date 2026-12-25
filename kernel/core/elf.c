/*
 * elf.c - Implementation of the ELF executable loader.
 */

#include "core/elf.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "fs/vfs.h"
#include "mm/addr.h"
#include "mm/heap.h"
#include "mm/mmu.h"
#include "mm/pmm.h"
#include "panic.h"
#include "sched/process.h"

#define ELF_PROG_FLAG_X 0x1
#define ELF_PROG_FLAG_W 0x2
#define ELF_PROG_FLAG_R 0x4

// Upper bound on program headers we will load, to cap the header allocation.
#define ELF_MAX_PHDRS 64

static int elf_check_header(struct elf64_header *hdr)
{
    if (hdr->identity[ELF_IDENT_MAG0] != ELF_MAG0 || hdr->identity[ELF_IDENT_MAG1] != ELF_MAG1
        || hdr->identity[ELF_IDENT_MAG2] != ELF_MAG2 || hdr->identity[ELF_IDENT_MAG3] != ELF_MAG3) {
        return -ENOEXEC;
    }

    if (hdr->identity[ELF_IDENT_CLASS] != ELF_CLASS_64) {
        return -ENOEXEC;
    }

    if (hdr->identity[ELF_IDENT_DATA] != ELF_DATA_2LSB) {
        return -ENOEXEC;
    }

    if (hdr->type != ELF_TYPE_EXEC) {
        return -ENOEXEC;
    }

    if (hdr->machine != ELF_MACHINE_AARCH64) {
        return -ENOEXEC;
    }

    return 0;
}

int elf_load(const char *path, unsigned long *pgd, uint64_t *entry_point)
{
    // A missing file is the caller's to report; execve returns the error to it.
    int pid = process_current_pid();
    if (pid < 0) {
        return pid;
    }
    // Held without a descriptor, so a process with a full table can still exec.
    int open_err = 0;
    struct vfs_file *file = vfs_open_file(path, O_RDONLY, (uint32_t)pid, &open_err);
    if (!file) {
        return open_err;
    }

    struct elf64_header ehdr;
    // A failed read is the read's error; only a file too short is not an image.
    int rc = vfs_file_pread(file, &ehdr, sizeof(struct elf64_header), 0);
    if (rc != sizeof(struct elf64_header)) {
        if (rc < 0 && rc != -EISDIR) {
            pr_err("elf: could not read ELF header (%d)\n", rc);
        }
        vfs_file_put(file);
        return rc < 0 ? rc : -ENOEXEC;
    }

    rc = elf_check_header(&ehdr);
    if (rc != 0) {
        pr_debug("elf: invalid ELF header\n");
        vfs_file_put(file);
        return rc;
    }

    if (ehdr.ph_num == 0 || ehdr.ph_num > ELF_MAX_PHDRS) {
        pr_debug("elf: bad program header count (%u)\n", ehdr.ph_num);
        vfs_file_put(file);
        return -ENOEXEC;
    }

    // Parsed with this struct's stride, so a file claiming another size describes other headers.
    if (ehdr.ph_entry_size != sizeof(struct elf64_program_header)) {
        pr_debug("elf: unexpected program header size (%u)\n", ehdr.ph_entry_size);
        vfs_file_put(file);
        return -ENOEXEC;
    }

    // Segments bypass the VA allocator: the image stays below its range, or the stack lands on it.
    if (ehdr.entry == 0 || ehdr.entry >= USER_VA_BASE) {
        pr_debug("elf: entry point 0x%lx outside the image region\n", (unsigned long)ehdr.entry);
        vfs_file_put(file);
        return -ENOEXEC;
    }

    *entry_point = ehdr.entry;

    size_t phdr_table_size = ehdr.ph_num * sizeof(struct elf64_program_header);
    // An offset no off_t can hold is a malformed image, not a read error.
    if (ehdr.ph_offset > (uint64_t)INT64_MAX - phdr_table_size) {
        pr_debug("elf: program header offset 0x%lx out of range\n", (unsigned long)ehdr.ph_offset);
        vfs_file_put(file);
        return -ENOEXEC;
    }

    struct elf64_program_header *phdrs = heap_malloc(phdr_table_size);
    if (!phdrs) {
        pr_err("elf: could not allocate memory for program headers\n");
        vfs_file_put(file);
        return -ENOMEM;
    }

    rc = vfs_file_pread(file, phdrs, phdr_table_size, (vfs_off_t)ehdr.ph_offset);
    if (rc != (int)phdr_table_size) {
        if (rc < 0) {
            pr_err("elf: could not read program headers (%d)\n", rc);
        }
        rc = rc < 0 ? rc : -ENOEXEC;
        goto out;
    }
    rc = 0;

    for (int i = 0; i < ehdr.ph_num; i++) {
        if (phdrs[i].type != ELF_PROG_LOAD) {
            continue;
        }

        uint64_t vaddr = phdrs[i].vaddr;
        uint64_t memsz = phdrs[i].mem_size;
        uint64_t filesz = phdrs[i].file_size;
        uint64_t offset = phdrs[i].offset;
        uint32_t flags = phdrs[i].flags;

        if (filesz > memsz) {
            pr_debug("elf: segment filesz > memsz\n");
            rc = -ENOEXEC;
            goto out;
        }
        if (memsz == 0) {
            continue;
        }
        // Off the null page, so a null dereference still faults; no wrap; below the VA range.
        if (vaddr < PAGE_SIZE || vaddr + memsz < vaddr || vaddr + memsz > USER_VA_BASE) {
            pr_debug("elf: segment [0x%lx,0x%lx) outside the image region\n", (unsigned long)vaddr,
                     (unsigned long)(vaddr + memsz));
            rc = -ENOEXEC;
            goto out;
        }
        if (offset > (uint64_t)INT64_MAX - filesz) {
            pr_debug("elf: segment file offset 0x%lx out of range\n", (unsigned long)offset);
            rc = -ENOEXEC;
            goto out;
        }

        uint64_t start_vpage = vaddr & ~0xFFFULL;
        uint64_t end_vpage = (vaddr + memsz + 0xFFFULL) & ~0xFFFULL;

        unsigned long mmu_flags =
            (flags & ELF_PROG_FLAG_X) ? MMU_PAGE_USER_CODE : MMU_PAGE_USER_DATA;

        for (uint64_t page = start_vpage; page < end_vpage; page += PAGE_SIZE) {
            void *kernel_vaddr;
            unsigned long current_paddr;
            unsigned long current_flags;
            int is_mapped = mmu_user_query(pgd, page, &current_paddr, &current_flags);

            if (is_mapped) {
                // Code and data may not share a page: no entry is both writable and executable.
                if ((current_flags ^ mmu_flags) & MMU_UXN) {
                    pr_debug("elf: code and data share the page at 0x%lx\n", (unsigned long)page);
                    rc = -ENOEXEC;
                    goto out;
                }
                kernel_vaddr = (void *)P2V(current_paddr);
            } else {
                kernel_vaddr = pmm_alloc_pages_nozero(1);
                if (!kernel_vaddr) {
                    rc = -ENOMEM;
                    goto out;
                }
                // Zeroed here: the bytes past filesz are the segment's BSS.
                pmm_clear_pages(kernel_vaddr, 1);
                if (mmu_user_map_page(pgd, page, V2P(kernel_vaddr), mmu_flags) != 0) {
                    pmm_free_page(kernel_vaddr);
                    rc = -ENOMEM;
                    goto out;
                }
            }

            uint64_t page_end = page + PAGE_SIZE;
            uint64_t copy_start_in_page = (vaddr > page) ? (vaddr - page) : 0;
            uint64_t segment_end_vaddr = vaddr + filesz;
            uint64_t copy_end_in_page;

            if (segment_end_vaddr <= page) {
                copy_end_in_page = 0;
            } else if (segment_end_vaddr >= page_end) {
                copy_end_in_page = PAGE_SIZE;
            } else {
                copy_end_in_page = segment_end_vaddr - page;
            }

            if (copy_start_in_page < copy_end_in_page) {
                uint64_t bytes_to_read = copy_end_in_page - copy_start_in_page;
                uint64_t file_offset = offset + (page + copy_start_in_page - vaddr);

                rc = vfs_file_pread(file, (void *)((uintptr_t)kernel_vaddr + copy_start_in_page),
                                    bytes_to_read, (vfs_off_t)file_offset);
                if (rc != (int)bytes_to_read) {
                    if (rc < 0) {
                        pr_err("elf: failed to read segment data (%d)\n", rc);
                    }
                    rc = rc < 0 ? rc : -ENOEXEC;
                    goto out;
                }
                rc = 0;
            }

            if (flags & ELF_PROG_FLAG_X) {
                process_flush_icache_range(kernel_vaddr, PAGE_SIZE);
            }
        }
    }

out:
    heap_free(phdrs);
    vfs_file_put(file);
    return rc;
}
