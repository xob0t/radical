/* Clean-room MIT implementation of elfx_remscn and elfx_update_shstrndx for BSD elftoolchain libelf,
 * matching the two extension entrypoints called by vitasdk/vita-toolchain's sce-elf.c.
 */
#include <sys/cdefs.h>
#include <sys/queue.h>
#include <gelf.h>
#include <libelf.h>
#include <stdlib.h>
#include "_libelf.h"

size_t elfx_remscn(Elf *e, Elf_Scn *scn) {
    if (!e || !scn || e->e_kind != ELF_K_ELF || scn->s_elf != e)
        return SHN_UNDEF;
    size_t removed_ndx = scn->s_ndx;
    if (removed_ndx == 0)
        return SHN_UNDEF;
    Elf_Scn *cur = STAILQ_FIRST(&e->e_u.e_elf.e_scn);
    while (cur && cur != scn)
        cur = STAILQ_NEXT(cur, s_next);
    if (!cur)
        return SHN_UNDEF;
    Elf_Scn *next = STAILQ_NEXT(cur, s_next);
    STAILQ_REMOVE(&e->e_u.e_elf.e_scn, cur, _Elf_Scn, s_next);
    for (Elf_Scn *it = next; it != NULL; it = STAILQ_NEXT(it, s_next)) {
        it->s_ndx--;
    }
    if (e->e_u.e_elf.e_nscn > 0)
        e->e_u.e_elf.e_nscn--;
    if (e->e_class == ELFCLASS32 && e->e_u.e_elf.e_ehdr.e_ehdr32) {
        e->e_u.e_elf.e_ehdr.e_ehdr32->e_shnum =
            (Elf32_Half)(e->e_u.e_elf.e_nscn < SHN_LORESERVE ? e->e_u.e_elf.e_nscn : 0);
    } else if (e->e_class == ELFCLASS64 && e->e_u.e_elf.e_ehdr.e_ehdr64) {
        e->e_u.e_elf.e_ehdr.e_ehdr64->e_shnum =
            (Elf64_Half)(e->e_u.e_elf.e_nscn < SHN_LORESERVE ? e->e_u.e_elf.e_nscn : 0);
    }
    e->e_flags |= ELF_F_DIRTY;
    (void)_libelf_release_scn(scn);
    return removed_ndx;
}

int elfx_update_shstrndx(Elf *e, size_t ndx) {
    if (!e || e->e_kind != ELF_K_ELF)
        return 0;
    e->e_u.e_elf.e_strndx = ndx;
    if (e->e_class == ELFCLASS32 && e->e_u.e_elf.e_ehdr.e_ehdr32) {
        e->e_u.e_elf.e_ehdr.e_ehdr32->e_shstrndx =
            (Elf32_Half)(ndx < SHN_LORESERVE ? ndx : SHN_XINDEX);
    } else if (e->e_class == ELFCLASS64 && e->e_u.e_elf.e_ehdr.e_ehdr64) {
        e->e_u.e_elf.e_ehdr.e_ehdr64->e_shstrndx =
            (Elf64_Half)(ndx < SHN_LORESERVE ? ndx : SHN_XINDEX);
    }
    if (ndx >= SHN_LORESERVE) {
        Elf_Scn *scn0 = STAILQ_FIRST(&e->e_u.e_elf.e_scn);
        if (scn0) {
            if (e->e_class == ELFCLASS32)
                scn0->s_shdr.s_shdr32.sh_link = (Elf32_Word)ndx;
            else
                scn0->s_shdr.s_shdr64.sh_link = (Elf64_Word)ndx;
            scn0->s_flags |= ELF_F_DIRTY;
        }
    }
    e->e_flags |= ELF_F_DIRTY;
    return 1;
}
