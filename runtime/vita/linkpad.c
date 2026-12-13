/* Padding in the code segment, sized by build.sh. vita-elf-create puts the module's SCE
 * data (~3.5 KB) after the end of the code segment and fails ("segment 1 overlaps") when
 * the code ends too close to the data segment's page; build.sh then grows this padding
 * just past that page boundary and links again. */
#include "linkpad.h"

__attribute__((used)) const unsigned char pt_link_pad[PT_LINK_PAD] = { 1 };
