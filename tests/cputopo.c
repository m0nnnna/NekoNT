/* CPU topology probe: GetActiveProcessorCount, GetLogicalProcessorInformation[Ex], GetSystemInfo. Writes stdout and C:\cputopo.txt. */
#include <windows.h>
#include <stdio.h>
static FILE *g_out;
static void out(const char *fmt, ...) { char b[512]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap); fputs(b, stdout); if (g_out) fputs(b, g_out); }
int main(void)
{
    g_out = fopen("C:\\cputopo.txt", "w");
    SYSTEM_INFO si; GetSystemInfo(&si); out("GetSystemInfo np %lu mask %#llx\n", si.dwNumberOfProcessors, (unsigned long long)si.dwActiveProcessorMask);
    out("GetActiveProcessorCount(ALL) %lu (0) %lu groups %u\n", GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), GetActiveProcessorCount(0), GetActiveProcessorGroupCount());
    out("KUSD ActiveProcessorCount %lu ActiveGroupCount %u\n", *(volatile ULONG *)0x7ffe03c0, *(volatile BYTE *)0x7ffe03c4);
    int counts[5] = {0};
    for (int r = 0; r < 5; r++) {
        DWORD len = 0; BOOL ok = GetLogicalProcessorInformationEx((LOGICAL_PROCESSOR_RELATIONSHIP)r, NULL, &len); DWORD e = GetLastError();
        BYTE *b = malloc(len ? len : 1); ok = GetLogicalProcessorInformationEx((LOGICAL_PROCESSOR_RELATIONSHIP)r, (void *)b, &len);
        out("Ex rel %d: probe err %lu, len %lu ok %d\n", r, e, len, ok);
        for (BYTE *p = b; ok && p < b + len; p += ((SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)p)->Size) {
            SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *x = (void *)p; counts[r]++;
            if (x->Relationship == RelationGroup) out("  group max %u active %u: [0] max %u active %u mask %#llx\n", x->Group.MaximumGroupCount, x->Group.ActiveGroupCount,
                x->Group.GroupInfo[0].MaximumProcessorCount, x->Group.GroupInfo[0].ActiveProcessorCount, (unsigned long long)x->Group.GroupInfo[0].ActiveProcessorMask);
            else if (x->Relationship == RelationCache) out("  cache L%u type %d %luK ways %u line %u mask %#llx\n", x->Cache.Level, x->Cache.Type, x->Cache.CacheSize >> 10, x->Cache.Associativity, x->Cache.LineSize, (unsigned long long)x->Cache.GroupMask.Mask);
            else if (x->Relationship == RelationNumaNode) out("  numa %lu mask %#llx\n", x->NumaNode.NodeNumber, (unsigned long long)x->NumaNode.GroupMask.Mask);
            else if (r != 0) out("  rel %d flags %u groups %u mask %#llx\n", x->Relationship, x->Processor.Flags, x->Processor.GroupCount, (unsigned long long)x->Processor.GroupMask[0].Mask);
        }
        free(b);
    }
    { DWORD len = 0; GetLogicalProcessorInformationEx(RelationAll, NULL, &len); out("Ex all len %lu\n", len); }
    DWORD len = 0; GetLogicalProcessorInformation(NULL, &len); DWORD e = GetLastError();
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION *l = malloc(len ? len : 1); BOOL ok = GetLogicalProcessorInformation(l, &len);
    int nc = 0, nt = 0, nl3 = 0; for (DWORD i = 0; ok && i < len / sizeof *l; i++) { if (l[i].Relationship == RelationProcessorCore) { nc++; nt += __builtin_popcountll(l[i].ProcessorMask); } if (l[i].Relationship == RelationCache && l[i].Cache.Level == 3) nl3++; }
    out("legacy: probe err %lu len %lu ok %d cores %d threads %d L3 %d\n", e, len, ok, nc, nt, nl3);
    if (g_out) fclose(g_out);
    return 0;
}
