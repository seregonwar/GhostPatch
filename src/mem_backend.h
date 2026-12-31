#ifndef CR_MEM_BACKEND_H
#define CR_MEM_BACKEND_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Process page-table inspection and CPU/DMAP fallback memory access.
   On firmware 14.42 a page with the XO bit (bit 58) must never be read or
   written through the direct map: doing so traps the console. Besides the
   guest PTE XO bit, 14.42 enables NPTXO in the hypervisor, which marks
   userland XO/text-container guest-physical pages as XO in the nested page
   tables; the direct map aliases the same guest-physical frame, so DMAP does
   not bypass that protection. On 10.01 the direct-map alias of an XO game
   page is a normal mapping without bit 58 and can be used to patch
   execute-only code (verified on hardware); the helpers allow that exception
   only on the 10.01 family and still refuse any page whose direct-map PTE
   itself carries the XO bit. */

int cr_page_xo(pid_t pid, uint64_t va, int *is_xo);
int cr_pte_probe(pid_t pid, uint64_t va, uint64_t *pte_out, uint64_t *pa_out,
                 uint64_t *dpte_out);
int cr_kernel_phys(uint64_t va, uint64_t *paddr, uint64_t *pte_out);
int cr_dmap_available(void);
/* True only on the 10.01 family, where DMAP may access process-XO pages
   through the non-XO direct-map alias. Always false on 14.42. */
int cr_dmap_xo_capable(void);
/* True only on the 14.42 firmware family: the GPU DMA backend (direct
   compute queue, GPU page-table rewrite, GC softc, XO exemption list) is
   built from 14.42 kernel offsets and must not run on other firmwares. */
int cr_fw_is_1442(void);
/* Read process memory through Sony's mdbg debug syscall (temporarily uses
   the coredump authid + full caps). Unlike the DMAP walk it is attempted
   before any page-table check and may be able to read execute-only pages.
   Returns 0 on success. */
int cr_mdbg_read(pid_t pid, uint64_t va, void *buf, size_t len);
int cr_dmap_read(pid_t pid, uint64_t va, void *buf, size_t len);
int cr_dmap_write(pid_t pid, uint64_t va, const void *buf, size_t len);

#endif
