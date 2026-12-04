#ifndef VMIA_CHECKPOINT_ABI_H
#define VMIA_CHECKPOINT_ABI_H

/* Cooperative Linux guest syscall. The saving worker exits and the restored
 * worker returns zero after the same instruction. */
#define VMIA_CHECKPOINT_SYSCALL 0x564d00

#endif
