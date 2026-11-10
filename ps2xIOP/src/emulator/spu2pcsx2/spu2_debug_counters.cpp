// LOCAL PATCH (GCC/Clang builds): spu2_port.cpp reads debug counters that TheRealAfsan's local copy of PCSX2's
// SPU2/Dma.cpp defines. Against unmodified PCSX2 sources they do not exist; weak zero-filled definitions keep the
// link working and yield to the real ones when present.
#if !defined(_MSC_VER)
__attribute__((weak)) unsigned long long g_admaBlocks[2][2], g_admaStale[2][2], g_admaZero[2][2], g_inputJumps[2][2];
#else
// MSVC has no weak symbols; unmodified PCSX2 sources never define these, so define them here.
unsigned long long g_admaBlocks[2][2], g_admaStale[2][2], g_admaZero[2][2], g_inputJumps[2][2];
#endif
