/* Clean-room MIT implementation of elfx_remscn and elfx_update_shstrndx for BSD elftoolchain libelf,
 * matching the two extension entrypoints called by vitasdk/vita-toolchain's sce-elf.c.
 */
#include <sys/cdefs.h>
#include <sys/queue.h>
#include <gelf.h>
#include <libelf.h>
#include <stdint.h>
#include <stdlib.h>
#include "_libelf.h"

static void *get_ehdr_ptr(Elf *e) {
    if (e->e_class == ELFCLASS32)
        return (void *)e->e_u.e_elf.e_ehdr.e_ehdr32;
    if (e->e_class == ELFCLASS64)
        return (void *)e->e_u.e_elf.e_ehdr.e_ehdr64;
    return NULL;
}

size_t elfx_remscn(Elf *e, Elf_Scn *scn) {
    if (!e || !scn || e->e_kind != ELF_K_ELF || scn->s_elf != e)
        return SHN_UNDEF;
    size_t removed_ndx = scn->s_ndx;
    if (removed_ndx == SHN_UNDEF)
        return SHN_UNDEF;

    Elf_Scn *cur = STAILQ_FIRST(&e->e_u.e_elf.e_scn);
    while (cur && cur != scn)
        cur = STAILQ_NEXT(cur, s_next);
    if (!cur)
        return SHN_UNDEF;

    size_t new_nscn = e->e_u.e_elf.e_nscn > 0 ? (e->e_u.e_elf.e_nscn - 1) : 0;
    if (e->e_class == ELFCLASS32 && new_nscn > UINT32_MAX)
        return SHN_UNDEF;

    void *eh = get_ehdr_ptr(e);
    if (eh) {
        if (!_libelf_setshnum(e, eh, e->e_class, new_nscn))
            return SHN_UNDEF;
        if (new_nscn < SHN_LORESERVE) {
            Elf_Scn *scn0 = STAILQ_FIRST(&e->e_u.e_elf.e_scn);
            if (scn0 && scn0->s_ndx == SHN_UNDEF) {
                if (e->e_class == ELFCLASS32)
                    scn0->s_shdr.s_shdr32.sh_size = 0;
                else
                    scn0->s_shdr.s_shdr64.sh_size = 0;
                (void)elf_flagshdr(scn0, ELF_C_SET, ELF_F_DIRTY);
            }
        }
    }

    /* Preserve successor before delegating queue removal and deallocation to _libelf_release_scn(). */
    Elf_Scn *next = STAILQ_NEXT(cur, s_next);
    (void)_libelf_release_scn(scn);

    for (Elf_Scn *it = next; it != NULL; it = STAILQ_NEXT(it, s_next)) {
        it->s_ndx--;
    }
    e->e_u.e_elf.e_nscn = new_nscn;
    e->e_flags |= ELF_F_DIRTY;
    return removed_ndx;
}

int elfx_update_shstrndx(Elf *e, size_t ndx) {
    if (!e || e->e_kind != ELF_K_ELF)
        return 0;
    if (e->e_class != ELFCLASS32 && e->e_class != ELFCLASS64)
        return 0;
    if (e->e_class == ELFCLASS32 && ndx > UINT32_MAX)
        return 0;
    if (ndx != SHN_UNDEF && (e->e_u.e_elf.e_nscn == 0 || ndx >= e->e_u.e_elf.e_nscn))
        return 0;

    void *eh = get_ehdr_ptr(e);
    if (eh) {
        if (!_libelf_setshstrndx(e, eh, e->e_class, ndx))
            return 0;
        if (ndx < SHN_LORESERVE) {
            Elf_Scn *scn0 = STAILQ_FIRST(&e->e_u.e_elf.e_scn);
            if (scn0 && scn0->s_ndx == SHN_UNDEF) {
                if (e->e_class == ELFCLASS32)
                    scn0->s_shdr.s_shdr32.sh_link = 0;
                else
                    scn0->s_shdr.s_shdr64.sh_link = 0;
                (void)elf_flagshdr(scn0, ELF_C_SET, ELF_F_DIRTY);
            }
        }
    }

    e->e_u.e_elf.e_strndx = ndx;
    e->e_flags |= ELF_F_DIRTY;
    return 1;
}
