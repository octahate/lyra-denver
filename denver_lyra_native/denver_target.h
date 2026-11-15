#ifndef LYRA_DENVER_TARGET_H
#define LYRA_DENVER_TARGET_H

#if !defined(__or1k__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__ || __SIZEOF_POINTER__ != 4
#error Denver requires little-endian 32-bit OpenRISC code
#endif

#undef __OR1K_DELAY__
#define __OR1K_DELAY_COMPAT__ 1
#ifdef __ASSEMBLER__
.nodelay
#else
__asm__(".nodelay");
#endif

#endif
