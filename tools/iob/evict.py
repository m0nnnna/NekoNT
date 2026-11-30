import sys,os,random
for l in sys.stdin:
    print(l,end='',flush=True)
    if l.startswith('evict'):
        fd=os.open(sys.argv[1],os.O_RDONLY); os.fsync(fd); size=os.fstat(fd).st_size
        # drop alternating chunks so cached reads come back partial
        for o in range(0,size,40960): os.posix_fadvise(fd,o+4096*random.randint(0,3),20480,os.POSIX_FADV_DONTNEED)
        os.close(fd)
