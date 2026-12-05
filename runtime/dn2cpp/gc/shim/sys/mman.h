/* Radical: bdwgc's pthread_support.c includes <sys/mman.h>, which newlib on the Vita doesn't have. Nothing from it
 * is used in our configuration (no mmap, no mprotect: PLATFORM_GETMEM, and the manual VDB of dn2cpp's write barriers), so it is empty. */
#pragma once
