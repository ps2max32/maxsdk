/* lwIP's copy and checksum (src/copy.c), set in lwipopts.h */
#ifndef MXCOPY_H
#define MXCOPY_H

void *mxnet_copy(void *to, const void *from, unsigned int n);
unsigned short mxnet_sum(const void *data, int len);

#endif
