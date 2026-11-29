/* The COM interfaces com.c implements, as indexes of its interface table
 * (g_if): the high bits of a method's magic, and what gpu_rec.c is told. */
#ifndef PROSTREET_COM_IF_H
#define PROSTREET_COM_IF_H
enum {
    IF_D3D9 = 1, IF_DEV, IF_TEX, IF_CUBETEX, IF_VB, IF_IB, IF_SURF, IF_SIMPLE,
    IF_VSHADER, IF_VDECL, IF_STATEBLOCK, IF_SWAPCHAIN, IF_QUERY,
    IF_DI8, IF_DIDEV, IF_DS, IF_DSBUF, IF_DIEFF, IF_EFFECT, IF_COUNT
};
#endif
