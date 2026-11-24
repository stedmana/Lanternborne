/* Guest file system: PS4 mount points mapped onto host directories.
 *   /app0, /hostapp  -> game package root (read-only by convention)
 *   /temp0, /download0, /data, and mounts added by SaveData -> user directory
 * Guest descriptors are small integers in our own table; stdio 0-2 pass through.
 * Paths containing ".." components are rejected rather than normalized. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#ifndef _WIN32
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
#define MAX_FILES 1024
#define MAX_MOUNTS 16

typedef struct { int64_t sec, nsec; } GuestTimespec;
typedef struct {
    uint32_t dev, ino;
    uint16_t mode, nlink;
    uint32_t uid, gid, rdev;
    GuestTimespec atime, mtime, ctime;
    int64_t size, blocks;
    uint32_t blksize, flags, gen;
    int32_t lspare;
    GuestTimespec birthtime;
} GuestStat;
_Static_assert(sizeof(GuestStat)==120,"FreeBSD stat layout");

typedef struct { char *names; size_t count, *offsets; unsigned char *types; } Listing;
/* commit: a save file opened for writing is written to a temporary copy (temp), which replaces
 * the file (commit) in one rename when closed: a crash or a kill mid-save leaves the old file. */
/* pins: operations using the descriptor right now (pin/unpin). A close marks the file closing (new operations
 * see EBADF) and waits for the pins to go before it closes the host descriptor and frees the slot: a close racing
 * a read can no longer close, or let an open reuse, the host descriptor the read is using.
 * regular: a regular file (fstat at open): read_retrying reads those to the end of the request. */
typedef struct {
    int used, host, dirty; Listing *dir; size_t position; char path[512]; char *commit, *temp;
    unsigned pins; int closing, regular;
} File;
typedef struct { char guest[64]; char host[512]; } Mount;
static File files[MAX_FILES];
static Mount mounts[MAX_MOUNTS];
static size_t mount_count, opens, reads, writes, missing;
static uint64_t bytes_read;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t unpinned=PTHREAD_COND_INITIALIZER; /* a closing file's last pin went (with lock) */

static int save_path(const char *p) { return p && !strncmp(p,"/savedata",9); }
static int temp_name(const char *name) {
    size_t n=strlen(name);
    return n>6 && !strcmp(name+n-6,".bbtmp");
}
/* Copies left by a crash (none of them open): removed when their directory is mounted. */
static void remove_stale_temps(const char *dir,int depth) {
    DIR *d=opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e=readdir(d));) {
        if (e->d_name[0]=='.') continue;
        char path[1024];
        if ((size_t)snprintf(path,sizeof(path),"%s/%s",dir,e->d_name)>=sizeof(path)) continue;
        if (temp_name(e->d_name)) {
            int open_now=0;
            for (int i=3;i<MAX_FILES;++i) if (files[i].used && files[i].temp && !strcmp(files[i].temp,path)) open_now=1;
            if (!open_now && !unlink(path)) printf("Runtime: removed %s (a save interrupted earlier; the file it would have replaced is intact)\n",path);
        } else if (depth<4 && e->d_type==DT_DIR) remove_stale_temps(path,depth+1);
    }
    closedir(d);
}

int runtime_file_mount(const char *guest,const char *host) {
    pthread_mutex_lock(&lock);
    for (size_t i=0;i<mount_count;++i) if (!strcmp(mounts[i].guest,guest)) {
        snprintf(mounts[i].host,sizeof(mounts[i].host),"%s",host);
        pthread_mutex_unlock(&lock); return 0;
    }
    if (mount_count==MAX_MOUNTS || strlen(guest)>=64 || strlen(host)>=512) { pthread_mutex_unlock(&lock); return -1; }
    snprintf(mounts[mount_count].guest,64,"%s",guest);
    snprintf(mounts[mount_count].host,512,"%s",host);
    ++mount_count;
    if (save_path(guest)) remove_stale_temps(host,0);
    pthread_mutex_unlock(&lock);
    return 0;
}
void runtime_file_unmount(const char *guest) {
    pthread_mutex_lock(&lock);
    for (size_t i=0;i<mount_count;++i) if (!strcmp(mounts[i].guest,guest)) {
        mounts[i]=mounts[--mount_count]; break;
    }
    pthread_mutex_unlock(&lock);
}
static int brazilian(void);
static char user_root[512]="user";
const char *runtime_file_user_dir(void) { return user_root; }
void runtime_file_configure(const char *app0,const char *user) {
    char path[600];
    snprintf(user_root,sizeof(user_root),"%s",user);
    if (brazilian()) puts("Runtime: Brazilian Portuguese requested (game text and voices redirected to porbr/ptb where present)");
    runtime_file_mount("/app0",app0);
    runtime_file_mount("/hostapp",app0);
    const char *writable[]={"temp0","download0","data"};
    mkdir(user,0755);
    for (int i=0;i<3;++i) {
        snprintf(path,sizeof(path),"%s/%s",user,writable[i]);
        mkdir(path,0755);
        char guest[32]; snprintf(guest,sizeof(guest),"/%s",writable[i]);
        runtime_file_mount(guest,path);
    }
}
/* The host path of a full guest path by the longest matching mount; 0 or ENOENT/ENAMETOOLONG. */
static int translate_mounted(const char *full,char *out,size_t size) {
    pthread_mutex_lock(&lock);
    size_t best=0; const Mount *m=NULL;
    for (size_t i=0;i<mount_count;++i) {
        size_t n=strlen(mounts[i].guest);
        if (!strncmp(full,mounts[i].guest,n) && (full[n]=='/' || !full[n]) && n>best) { best=n; m=&mounts[i]; }
    }
    int result=0;
    if (!m) result=ENOENT;
    else if ((size_t)snprintf(out,size,"%s%s",m->host,full+best)>=size) result=ENAMETOOLONG;
    pthread_mutex_unlock(&lock);
    return result;
}
/* Brazilian Portuguese (BB_LANGUAGE=17; technique of Lantern Engine's file.c): the game can fall back to another
 * language despite system language 17, so its text (dvdroot_ps4/msg|menu/<language>/) and voice banks
 * (dvdroot_ps4/sound/<name>_<voice>.fsb) are redirected to the Brazilian ones (porbr, ptb) when those exist. The
 * guest path is rewritten, not the host path, so mounts (mods) still apply. 1 and `localized` set when the path
 * has a Brazilian counterpart. */
static int brazilian(void) {
    static int value=-1;
    int v=__atomic_load_n(&value,__ATOMIC_RELAXED);
    if (v<0) { const char *e=getenv("BB_LANGUAGE"); v=e && !strcmp(e,"17"); __atomic_store_n(&value,v,__ATOMIC_RELAXED); }
    return v;
}
static int brazilian_path(const char *full,char *localized,size_t size) {
    const char *relative=!strncmp(full,"/app0/",6) ? full+6 : !strncmp(full,"/hostapp/",9) ? full+9 : NULL;
    if (!relative || strncmp(relative,"dvdroot_ps4/",12) || strlen(full)>=size) return 0;
    const char *part=relative+12;
    const char *folder=!strncmp(part,"msg/",4) ? part+4 : !strncmp(part,"menu/",5) ? part+5 : NULL;
    if (folder) {
        static const char *const languages[]={"engus","enggb","rusru","jpnjp","frafr","spaes","spaar","deude","itait","porpt"};
        for (size_t i=0;i<sizeof(languages)/sizeof(*languages);++i) {
            if (strncmp(folder,languages[i],5) || folder[5]!='/') continue;
            strcpy(localized,full);
            memcpy(localized+(folder-full),"porbr",5);
            return 1;
        }
    } else if (!strncmp(part,"sound/",6)) {
        const char *suffix=strrchr(part+6,'_');
        static const char *const voices[]={"eng","ded","esa","ese","frf","iti","jaj"};
        if (!suffix || strlen(suffix)!=8 || strcmp(suffix+4,".fsb")) return 0;
        for (size_t i=0;i<sizeof(voices)/sizeof(*voices);++i) {
            if (strncmp(suffix+1,voices[i],3)) continue;
            strcpy(localized,full);
            memcpy(localized+(suffix+1-full),"ptb",3);
            return 1;
        }
    }
    return 0;
}
/* Resolve a guest path to a host path; returns 0 or a host errno. */
static int translate(const char *guest,char *out,size_t size) {
    if (!guest || !*guest) return ENOENT;
    char buffer[1024];
    if (guest[0]!='/') snprintf(buffer,sizeof(buffer),"/app0/%s",guest);
    else snprintf(buffer,sizeof(buffer),"%s",guest);
    for (const char *p=buffer;(p=strstr(p,".."));p+=2)
        if ((p==buffer || p[-1]=='/') && (p[2]==0 || p[2]=='/')) return EACCES;
    int result=-1;
    if (brazilian()) {
        char localized[1024], host[1024];
        struct stat st;
        if (brazilian_path(buffer,localized,sizeof(localized)) && !translate_mounted(localized,host,sizeof(host)) &&
            !stat(host,&st) && S_ISREG(st.st_mode))
            result=(size_t)snprintf(out,size,"%s",host)>=size ? ENAMETOOLONG : 0;
    }
    if (result<0) result=translate_mounted(buffer,out,size);
    if (result==ENOENT) fprintf(stderr,"Runtime: no mount for guest path %s\n",guest);
    /* BB_FILE_TRACE=1: every guest path the game opens, stats or checks (mods, missing files). */
    static int trace=-1;
    if (trace<0) { const char *t=getenv("BB_FILE_TRACE"); trace=t && t[0]=='1'; }
    if (trace) printf("File trace: %s -> %s\n",guest,result ? "(no mount)" : out);
    return result;
}
/* The PS4's file system ignores case, and the game asks for lower-case names
 * (adhoc/font/dbgfont14h.ccm): files from mods or dumps made elsewhere keep their own case.
 * After a miss, the host path is matched component by component ignoring case; true when it was
 * corrected (same length: only case differs). Only on misses: no cost for found files. */
static int fix_case(char *path) {
    if (path[0]!='/') return 0;
    char out[1024]="", trial[1024], part[256];
    const char *p=path;
    while (*p) {
        while (*p=='/') ++p;
        if (!*p) break;
        const char *end=strchr(p,'/');
        size_t len=end ? (size_t)(end-p) : strlen(p);
        if (len>=sizeof(part)) return 0;
        memcpy(part,p,len); part[len]=0;
        if ((size_t)snprintf(trial,sizeof(trial),"%s/%s",out,part)>=sizeof(trial)) return 0;
        if (access(trial,F_OK)) {
            DIR *d=opendir(out[0] ? out : "/");
            if (!d) return 0;
            int found=0;
            for (struct dirent *e;(e=readdir(d));)
                if (!strcasecmp(e->d_name,part)) { snprintf(trial,sizeof(trial),"%s/%s",out,e->d_name); found=1; break; }
            closedir(d);
            if (!found) return 0;
        }
        memcpy(out,trial,strlen(trial)+1);
        p+=len;
    }
    if (!strcmp(out,path) || strlen(out)!=strlen(path)) return 0;
    memcpy(path,out,strlen(out)+1);
    return 1;
}
static int host_flags(int flags) {
    int r;
    switch (flags&3) { case 0: r=O_RDONLY; break; case 1: r=O_WRONLY; break; default: r=O_RDWR; }
    if (flags&0x4) r|=O_NONBLOCK;
    if (flags&0x8) r|=O_APPEND;
    if (flags&0x80) r|=O_SYNC;
    if (flags&0x200) r|=O_CREAT;
    if (flags&0x400) r|=O_TRUNC;
    if (flags&0x800) r|=O_EXCL;
    if (flags&0x20000) r|=O_DIRECTORY;
    return r|O_CLOEXEC;
}
static void free_listing(Listing *l) { if (l) { free(l->names); free(l->offsets); free(l->types); free(l); } }
static Listing *list_directory(const char *path) {
    DIR *d=opendir(path);
    if (!d) return NULL;
    Listing *l=calloc(1,sizeof(*l));
    size_t capacity=0,bytes=0,cap_names=0;
    struct dirent *e;
    while (l && (e=readdir(d))) {
        if (temp_name(e->d_name)) continue;
        size_t n=strlen(e->d_name)+1;
        if (l->count==capacity) {
            capacity=capacity ? capacity*2 : 64;
            l->offsets=realloc(l->offsets,capacity*sizeof(size_t));
            l->types=realloc(l->types,capacity);
        }
        if (bytes+n>cap_names) { cap_names=(bytes+n)*2; l->names=realloc(l->names,cap_names); }
        if (!l->offsets || !l->types || !l->names) { fputs("Out of memory listing directory\n",stderr); exit(1); }
        memcpy(l->names+bytes,e->d_name,n);
        l->offsets[l->count]=bytes;
        unsigned char type=e->d_type;
        if (type==DT_LNK || type==DT_UNKNOWN) {
            struct stat entry;
            if (!fstatat(dirfd(d),e->d_name,&entry,0))
                type=S_ISDIR(entry.st_mode) ? DT_DIR : S_ISREG(entry.st_mode) ? DT_REG : type;
        }
        l->types[l->count]=type==DT_DIR ? 4 : type==DT_REG ? 8 : type==DT_LNK ? 10 : 0;
        ++l->count; bytes+=n;
    }
    closedir(d);
    return l;
}
static void convert_stat(const struct stat *s,GuestStat *g) {
    memset(g,0,sizeof(*g));
    g->dev=(uint32_t)s->st_dev; g->ino=(uint32_t)s->st_ino;
    g->mode=(uint16_t)s->st_mode; g->nlink=(uint16_t)s->st_nlink;
    g->size=s->st_size; g->blocks=s->st_blocks; g->blksize=(uint32_t)s->st_blksize;
    g->atime=(GuestTimespec){s->st_atim.tv_sec,s->st_atim.tv_nsec};
    g->mtime=(GuestTimespec){s->st_mtim.tv_sec,s->st_mtim.tv_nsec};
    g->ctime=(GuestTimespec){s->st_ctim.tv_sec,s->st_ctim.tv_nsec};
    g->birthtime=g->ctime;
}
static File *get(int fd) {
    if (fd<3 || fd>=MAX_FILES || !files[fd].used || files[fd].closing) return NULL;
    return &files[fd];
}
/* A guest descriptor held for one operation: file NULL for stdio (0-2, host = fd) and for a bad descriptor
 * (host -1). The File stays valid, and its host descriptor open, until unpin. */
typedef struct { File *file; int host, regular; } Pinned;
static Pinned pin(int fd) {
    if (fd>=0 && fd<3) return (Pinned){NULL,fd,0};
    pthread_mutex_lock(&lock);
    File *f=get(fd);
    if (f) ++f->pins;
    pthread_mutex_unlock(&lock);
    return f ? (Pinned){f,f->host,f->regular} : (Pinned){NULL,-1,0};
}
static void unpin(Pinned p) {
    if (!p.file) return;
    pthread_mutex_lock(&lock);
    if (!--p.file->pins && p.file->closing) pthread_cond_broadcast(&unpinned);
    pthread_mutex_unlock(&lock);
}
/* BB_AUDIO_TRACE=1: sound file opens and failed reads (missing game sounds). */
static int audio_trace(void) { static int v=-1; if (v<0) { const char *e=getenv("BB_AUDIO_TRACE"); v=e && e[0]=='1'; } return v; }
/* BB_SAVE_TRACE=1: every operation on save files (/savedataN). */
static int save_trace(void) { static int v=-1; if (v<0) { const char *e=getenv("BB_SAVE_TRACE"); v=e && e[0]=='1'; } return v; }
/* Game mounts (including linked mod overlays) are read-only. Saves use other mounts. */
static int game_path(const char *p) {
    if (!p || !*p) return 0;
    if (*p!='/') return 1;
    return (!strncmp(p,"/app0",5) && (!p[5] || p[5]=='/')) ||
           (!strncmp(p,"/hostapp",8) && (!p[8] || p[8]=='/'));
}
/* Saves (/savedataN): see File. The copy starts as the old file unless the open truncates. */
static unsigned temp_serial;
static int copy_contents(int from,int to) {
    char buffer[65536];
    for (;;) {
        ssize_t n=read(from,buffer,sizeof(buffer));
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return n<0 ? -1 : 0;
        for (ssize_t done=0; done<n;) {
            ssize_t w=write(to,buffer+done,(size_t)(n-done));
            if (w<0 && errno==EINTR) continue;
            if (w<0) return -1;
            done+=w;
        }
    }
}
/* A save file open for writing is its copy to the operations by path too (the game stats the
 * file it is writing, which may not exist yet: it renames the old one to its backup first). */
static void current_copy(char *path,size_t size,int write) {
    pthread_mutex_lock(&lock);
    for (int i=3;i<MAX_FILES;++i)
        if (files[i].used && files[i].commit && !strcmp(files[i].commit,path)) { snprintf(path,size,"%s",files[i].temp); files[i].dirty|=write; break; }
    pthread_mutex_unlock(&lock);
}
/* Returns the descriptor of the copy, or -(errno). */
static int open_for_commit(const char *path,const char *source,int flags,int mode,char **commit,char **temp) {
    int hf=host_flags(flags);
    struct stat s;
    int exists=!stat(source,&s);
    if (exists && !S_ISREG(s.st_mode)) { int h=open(path,hf,mode ? mode : 0644); return h<0 ? -errno : h; }
    if (exists && (hf&O_CREAT) && (hf&O_EXCL)) return -EEXIST;
    if (!exists && !(hf&O_CREAT)) return -ENOENT;
    size_t n=strlen(path)+32;
    char *t=malloc(n), *c=strdup(path);
    if (!t || !c) { free(t); free(c); return -ENOMEM; }
    snprintf(t,n,"%s.%u.bbtmp",path,__atomic_add_fetch(&temp_serial,1,__ATOMIC_RELAXED));
    int out=open(t,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,exists ? (int)(s.st_mode&07777) : mode ? mode : 0644);
    int e=out<0 ? errno : 0;
    if (!e && exists && !(hf&O_TRUNC)) {
        int in=open(source,O_RDONLY|O_CLOEXEC);
        if (in<0 || copy_contents(in,out)) e=errno ? errno : EIO;
        if (in>=0) close(in);
    }
    if (out>=0) close(out);
    int host=e ? -1 : open(t,hf&~(O_CREAT|O_EXCL|O_TRUNC));
    if (host<0) {
        if (!e) e=errno;
        unlink(t); free(t); free(c);
        return -e;
    }
    *commit=c; *temp=t;
    return host;
}
static void sync_directory(const char *file) {
    char dir[1024];
    snprintf(dir,sizeof(dir),"%s",file);
    char *slash=strrchr(dir,'/');
    if (!slash) return;
    *slash=0;
    int d=open(dir,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (d>=0) { fsync(d); close(d); }
}
static int commit_file(const File *f) {
    if (!f->dirty) { close(f->host); unlink(f->temp); return 0; } /* opened for writing, not written */
    int e=fsync(f->host) ? errno : 0;
    close(f->host);
    if (!e && rename(f->temp,f->commit)) e=errno;
    if (e) {
        fprintf(stderr,"Runtime: save file %s not replaced (%s); the old one is kept\n",f->path,strerror(e));
        unlink(f->temp);
        return -e;
    }
    sync_directory(f->commit);
    return 0;
}
/* Map-area read-ahead (BB_MAP_READAHEAD, default on; technique of Lantern Engine's file_stream.c prefetch): the
 * first time the game opens a file in a map folder (/map/mXX_.../), a low-priority thread reads that folder's
 * files once (each at most BB_MAP_READAHEAD_FILE_MB, default 32 MiB; at most BB_MAP_READAHEAD_MB, default 1024 MiB
 * per folder; 1 MiB reads) so the area's later streaming finds them in the page cache: slow SD cards and FUSE/SAF
 * storage hitch less while walking. It reads only while the game's own reads are idle (none in flight, the last
 * one 500 ms ago), and only while MemAvailable stays above BB_MAP_READAHEAD_FREE_MB (default 1536 MiB): page cache
 * competes with the game's memory on small devices. Real reads, not posix_fadvise(WILLNEED), which FUSE may
 * ignore. BB_MAP_READAHEAD=0 turns it off. */
enum { RA_QUEUE=32, RA_SEEN=1024, RA_CHUNK=1<<20, RA_PATH=1024 };
#define RA_IDLE_NS UINT64_C(500000000)
static pthread_mutex_t ra_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ra_wake=PTHREAD_COND_INITIALIZER;
static char ra_queue[RA_QUEUE][RA_PATH];
static unsigned ra_head, ra_tail, ra_seen_count;
static uint64_t ra_seen[RA_SEEN];
static int ra_started;
static uint64_t ra_folder_limit, ra_file_limit, ra_free_limit;
static uint64_t game_reads_in_flight, last_game_read_ns, ra_files, ra_bytes, ra_folders, ra_skipped_memory;
static uint64_t ra_now_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000000+(uint64_t)t.tv_nsec;
}
static uint64_t ra_megabytes(const char *name,uint64_t fallback) {
    const char *v=getenv(name);
    return (v && *v ? strtoull(v,NULL,10) : fallback)<<20;
}
static int readahead_on(void) {
    static int on=-1;
    int v=__atomic_load_n(&on,__ATOMIC_ACQUIRE);
    if (v<0) {
        const char *e=getenv("BB_MAP_READAHEAD");
        ra_folder_limit=ra_megabytes("BB_MAP_READAHEAD_MB",1024);
        ra_file_limit=ra_megabytes("BB_MAP_READAHEAD_FILE_MB",32);
        ra_free_limit=ra_megabytes("BB_MAP_READAHEAD_FREE_MB",1536);
        v=!(e && e[0]=='0');
        __atomic_store_n(&on,v,__ATOMIC_RELEASE);
    }
    return v;
}
/* Around every read of the game: the read-ahead waits for them. */
static void game_read_begin(void) { __atomic_add_fetch(&game_reads_in_flight,1,__ATOMIC_RELAXED); }
static void game_read_end(void) {
    const int err=errno;
    __atomic_store_n(&last_game_read_ns,ra_now_ns(),__ATOMIC_RELAXED);
    __atomic_sub_fetch(&game_reads_in_flight,1,__ATOMIC_RELAXED);
    errno=err;
}
static uint64_t mem_available(void) { /* bytes; UINT64_MAX when unknown */
    int f=open("/proc/meminfo",O_RDONLY|O_CLOEXEC);
    if (f<0) return UINT64_MAX;
    char text[2048];
    ssize_t n=read(f,text,sizeof(text)-1);
    close(f);
    if (n<=0) return UINT64_MAX;
    text[n]=0;
    const char *at=strstr(text,"MemAvailable:");
    return at ? strtoull(at+13,NULL,10)<<10 : UINT64_MAX;
}
static void readahead_file(const char *path,unsigned char *buffer) {
    int f=open(path,O_RDONLY|O_CLOEXEC);
    if (f<0) return;
    (void)posix_fadvise(f,0,0,POSIX_FADV_SEQUENTIAL);
    for (uint64_t at=0; at<ra_file_limit;) {
        while (__atomic_load_n(&game_reads_in_flight,__ATOMIC_RELAXED) ||
               ra_now_ns()<__atomic_load_n(&last_game_read_ns,__ATOMIC_RELAXED)+RA_IDLE_NS) {
            struct timespec t={0,20000000}; nanosleep(&t,NULL);
        }
        const ssize_t n=pread(f,buffer,RA_CHUNK,(off_t)at);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) break;
        at+=(uint64_t)n;
        __atomic_add_fetch(&ra_bytes,(uint64_t)n,__ATOMIC_RELAXED);
        if (n<RA_CHUNK) break;
    }
    close(f);
    __atomic_add_fetch(&ra_files,1,__ATOMIC_RELAXED);
}
static void readahead_folder(const char *folder,unsigned char *buffer) {
    DIR *d=opendir(folder);
    if (!d) return;
    uint64_t total=0;
    for (struct dirent *e; (e=readdir(d));) {
        if (e->d_name[0]=='.') continue;
        char path[RA_PATH+300];
        if ((size_t)snprintf(path,sizeof(path),"%s/%s",folder,e->d_name)>=sizeof(path)) continue;
        struct stat st;
        if (stat(path,&st) || !S_ISREG(st.st_mode) || !st.st_size) continue;
        const uint64_t size=(uint64_t)st.st_size<ra_file_limit ? (uint64_t)st.st_size : ra_file_limit;
        if (total+size>ra_folder_limit) break;
        const uint64_t available=mem_available();
        if (available!=UINT64_MAX && available<ra_free_limit+size) { __atomic_add_fetch(&ra_skipped_memory,1,__ATOMIC_RELAXED); break; }
        readahead_file(path,buffer);
        total+=size;
    }
    closedir(d);
    __atomic_add_fetch(&ra_folders,1,__ATOMIC_RELAXED);
}
static void *readahead_thread(void *unused) {
    (void)unused;
    pthread_setname_np(pthread_self(),"bb:readahead");
    struct sched_param param={0};
    if (sched_setscheduler(0,SCHED_IDLE,&param)) setpriority(PRIO_PROCESS,0,19); /* this thread only (Linux) */
    unsigned char *buffer=malloc(RA_CHUNK);
    if (!buffer) return NULL;
    char folder[RA_PATH];
    for (;;) {
        pthread_mutex_lock(&ra_lock);
        while (ra_head==ra_tail) pthread_cond_wait(&ra_wake,&ra_lock);
        memcpy(folder,ra_queue[ra_head%RA_QUEUE],sizeof(folder));
        ++ra_head;
        pthread_mutex_unlock(&ra_lock);
        readahead_folder(folder,buffer);
    }
    return NULL;
}
/* After the game opened guest (host path `host`). */
static void readahead_note(const char *guest,const char *host) {
    const char *map=strstr(guest,"/map/m");
    if (!map || !strchr(map+5,'/') || !readahead_on()) return;
    const char *slash=strrchr(host,'/');
    if (!slash || slash==host || (size_t)(slash-host)>=RA_PATH) return;
    uint64_t hash=UINT64_C(0xcbf29ce484222325);
    for (const char *p=host; p<slash; ++p) hash=(hash^(unsigned char)*p)*UINT64_C(0x100000001b3);
    pthread_mutex_lock(&ra_lock);
    for (unsigned i=0;i<ra_seen_count;++i) if (ra_seen[i]==hash) { pthread_mutex_unlock(&ra_lock); return; }
    if (ra_seen_count==RA_SEEN || ra_tail-ra_head==RA_QUEUE) { pthread_mutex_unlock(&ra_lock); return; }
    ra_seen[ra_seen_count++]=hash;
    char *slot=ra_queue[ra_tail%RA_QUEUE];
    memcpy(slot,host,(size_t)(slash-host));
    slot[slash-host]=0;
    ++ra_tail;
    const int start=!ra_started;
    ra_started=1;
    pthread_cond_signal(&ra_wake);
    pthread_mutex_unlock(&ra_lock);
    if (start) {
        pthread_t thread; pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr,PTHREAD_CREATE_DETACHED);
        if (pthread_create(&thread,&attr,readahead_thread,NULL))
            fputs("Runtime: map read-ahead thread could not start\n",stderr);
        else printf("Runtime: map read-ahead on (BB_MAP_READAHEAD=0 turns it off): %llu MiB per folder, %llu MiB per file, "
                    "while more than %llu MiB are available\n",(unsigned long long)(ra_folder_limit>>20),
                    (unsigned long long)(ra_file_limit>>20),(unsigned long long)(ra_free_limit>>20));
        pthread_attr_destroy(&attr);
    }
}
/* All operations return >=0 or -(host errno); wrappers adapt the convention. */
static int64_t do_open(const char *guest,int flags,int mode) {
    if (game_path(guest) && (flags & (3|0x8|0x200|0x400|0x800))) return -EROFS;
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    char *commit=NULL, *temp=NULL, current[1024];
    snprintf(current,sizeof(current),"%s",path);
    if (save_path(guest)) current_copy(current,sizeof(current),0);
    int host;
    if (save_path(guest) && (flags&3)) {
        host=open_for_commit(path,current,flags,mode,&commit,&temp);
        if (host<0) { errno=-host; host=-1; }
    } else {
        host=open(current,host_flags(flags),mode ? mode : 0644);
        if (host<0 && errno==ENOENT && !(flags&0x200) && !save_path(guest) && fix_case(current)) {
            host=open(current,host_flags(flags),mode ? mode : 0644);
            snprintf(path,sizeof(path),"%s",current); // the directory listing below uses it
        }
    }
    if (save_trace() && save_path(guest))
        printf("Save trace: open(%s, flags 0x%x) -> host %d%s%s\n",guest,flags,host,temp ? ", copy " : "",temp ? temp : "");
    if (host<0) {
        e=errno;
        if (e==ENOENT) { ++missing; printf("Runtime: open(%s) -> not found\n",guest); }
        return -e;
    }
    struct stat s;
    Listing *dir=NULL;
    const int have_stat=!fstat(host,&s);
    if (have_stat && S_ISDIR(s.st_mode)) dir=list_directory(path);
    pthread_mutex_lock(&lock);
    int fd=-1;
    for (int i=3;i<MAX_FILES;++i) if (!files[i].used) { fd=i; break; }
    if (fd<0) {
        pthread_mutex_unlock(&lock); close(host); free_listing(dir);
        if (temp) unlink(temp);
        free(commit); free(temp); return -EMFILE;
    }
    files[fd]=(File){.used=1,.host=host,.dir=dir,.commit=commit,.temp=temp,.regular=!dir && have_stat && S_ISREG(s.st_mode)};
    snprintf(files[fd].path,sizeof(files[fd].path),"%s",guest);
    ++opens;
    pthread_mutex_unlock(&lock);
    if (audio_trace() && strstr(guest,"sound/")) printf("Audio trace: open(%s) -> fd %d, %lld bytes\n",guest,fd,(long long)s.st_size);
    const char *mod_trace=getenv("BB_MOD_TRACE"), *mod_root=getenv("BB_MODS_DIR");
    if (mod_trace && mod_trace[0]=='1' && mod_root) {
        char actual[PATH_MAX],root[PATH_MAX];
        static unsigned traced;
        if (realpath(path,actual) && realpath(mod_root,root)) {
            size_t n=strlen(root);
            if (!strncmp(actual,root,n) && actual[n]=='/' &&
                __atomic_fetch_add(&traced,1,__ATOMIC_RELAXED)<32)
                printf("Mods: open %s -> %s\n",guest,actual);
        }
    }
    if (save_trace() && save_path(guest)) printf("Save trace: open(%s) -> fd %d\n",guest,fd);
    if (!dir && !save_path(guest)) readahead_note(guest,path);
    return fd;
}
static int64_t do_close(int fd) {
    if (fd>=0 && fd<3) return 0;
    pthread_mutex_lock(&lock);
    File *f=get(fd);
    if (!f) { pthread_mutex_unlock(&lock); return -EBADF; }
    f->closing=1; /* new operations get EBADF; the slot stays taken until the last pin goes */
    while (f->pins) pthread_cond_wait(&unpinned,&lock);
    File closed=*f;
    *f=(File){0};
    pthread_mutex_unlock(&lock);
    free_listing(closed.dir);
    int result=0;
    if (closed.temp) result=commit_file(&closed);
    else close(closed.host);
    if (save_trace() && save_path(closed.path))
        printf("Save trace: close(fd %d, %s)%s -> %d\n",fd,closed.path,closed.temp ? closed.dirty ? " commit" : " unwritten" : "",result);
    free(closed.commit); free(closed.temp);
    return result;
}
/* pin for a write: a save file's copy is committed at close only once written. */
static Pinned pin_written(int fd) {
    Pinned p=pin(fd);
    File *f=p.file;
    if (f) {
        if (!f->dirty && save_trace() && save_path(f->path)) printf("Save trace: first write to fd %d (%s)\n",fd,f->path);
        f->dirty=1;
    }
    return p;
}
/* The GPU side is told of the write first (runtime_memory_note_write: its tracking unprotects the
 * range). Pages protected again meanwhile would make the kernel's copy fail with EFAULT instead
 * of faulting to our handler: a user-mode write to each page first goes through the handler. */
static void touch_for_write(void *buffer,uint64_t size) {
    if (!size) return;
    uintptr_t p=(uintptr_t)buffer & ~(uintptr_t)4095, end=(uintptr_t)buffer+size;
    for (; p<end; p+=4096) {
        volatile unsigned char *b=(volatile unsigned char *)(p<(uintptr_t)buffer ? (uintptr_t)buffer : p);
        *b=*b;
    }
}
/* A page protected again between the touch and the kernel's copy (the GPU side re-arms its write
 * traps): EFAULT with nothing read, or, when the page is past the start, a SHORT read without an
 * error (the kernel returns what it copied). A short read reached the game as the end of its data
 * (unified memory arms many more traps: the game stopped with its own exception, exit 23, while an
 * area streamed in). So the rest is read too, the pages touched again, until the request is full,
 * the file ends (0) or a real error; EFAULT with nothing read is retried a few times as before. */
static ssize_t read_retrying(int h,int regular,void *buffer,uint64_t size,int64_t offset,int positional) {
    /* Only a regular file (known since the open: no fstat per read) is read to the end of the request: a
     * pipe, socket or device returns what it has, and asking it for more would block. */
    uint64_t done=0;
    int faults=0;
    while (done<size) {
        unsigned char *at=(unsigned char *)buffer+done;
        const ssize_t n=positional ? pread(h,at,size-done,offset+(int64_t)done) : read(h,at,size-done);
        if (n>0) { done+=(uint64_t)n; if (!regular) break; continue; }
        if (n==0) break; /* the end of the file */
        if (errno==EINTR) continue;
        if (errno!=EFAULT || ++faults>8) {
            if (done) break; /* what was read so far: the next read reports the error */
            return -1;
        }
        touch_for_write(at,size-done);
    }
    return (ssize_t)done;
}
/* bbport: reads the guest sees fail or come back short are always logged (logging only, nothing
 * about the read changes): the first 50 lines of a run, then only counted (totals in
 * runtime_file_report). Short: some bytes came back, fewer than asked, while the regular file has
 * more (offset + got < size by fstat); the guest may take it for the end of the file. The trap
 * reasons are those of the page of the first byte not copied (runtime_memory_trap_reasons).
 * h < 0: the guest's descriptor is unknown (EBADF). errno is kept. */
#define READ_LOG_LINES 50
static size_t failed_reads, short_reads, read_log_lines;
static void note_read(int fd,int h,const void *buffer,uint64_t size,int64_t offset,int positional,ssize_t n) {
    const int err=errno;
    long long at=-1,length=-1;
    if (n>=0) {
        struct stat st;
        if (h<0 || fstat(h,&st) || !S_ISREG(st.st_mode)) { errno=err; return; }
        at=positional ? (long long)offset+n : (long long)lseek(h,0,SEEK_CUR);
        length=(long long)st.st_size;
        if (at<0 || at>=length) { errno=err; return; } /* the end of the file: not short */
        __atomic_add_fetch(&short_reads,1,__ATOMIC_RELAXED);
    } else __atomic_add_fetch(&failed_reads,1,__ATOMIC_RELAXED);
    const size_t line=__atomic_fetch_add(&read_log_lines,1,__ATOMIC_RELAXED);
    if (line<READ_LOG_LINES) {
        const File *f=get(fd);
        char name[560],position[96]="";
        if (f && f->path[0]) snprintf(name,sizeof(name),"fd %d \"%s\"",fd,f->path);
        else snprintf(name,sizeof(name),"fd %d",fd);
        if (n>=0) snprintf(position,sizeof(position),", file position %lld of %lld",at,length);
        else if (positional) snprintf(position,sizeof(position),", @%lld",(long long)offset);
        const uintptr_t first=(uintptr_t)buffer+(n>0 ? (uintptr_t)n : 0);
        printf("Runtime: %s read #%zu: %s(%s%s) guest %#lx, requested %llu, got %lld, errno %d (%s); "
               "trap reasons of the first byte not copied (%#lx): %#x\n",
               n<0 ? "failed" : "short",line+1,positional ? "pread" : "read",name,position,
               (unsigned long)(uintptr_t)buffer,(unsigned long long)size,(long long)n,n<0 ? err : 0,
               n<0 ? strerror(err) : "none",(unsigned long)first,runtime_memory_trap_reasons(first));
        if (line+1==READ_LOG_LINES)
            printf("Runtime: %d read problems logged; further ones are only counted (failed/short reads in the report)\n",READ_LOG_LINES);
    }
    errno=err;
}
static int64_t do_read(int fd,void *buffer,uint64_t size) {
    const Pinned p=pin(fd);
    const int h=p.host;
    if (h<0) { errno=EBADF; note_read(fd,-1,buffer,size,0,0,-1); return -EBADF; }
    runtime_memory_note_write((uintptr_t)buffer,size);
    void *guard=runtime_memory_io_begin((uintptr_t)buffer,size); /* no granule promotion freezes the pages meanwhile */
    touch_for_write(buffer,size);
    game_read_begin();
    ssize_t n=read_retrying(h,p.regular,buffer,size,0,0);
    game_read_end();
    if (n<0 || (n>0 && (uint64_t)n<size)) note_read(fd,h,buffer,size,0,0,n);
    runtime_memory_io_end(guard);
    const int err=errno;
    unpin(p);
    errno=err;
    if (n<0) { if (audio_trace()) printf("Audio trace: read(fd %d, %llu) failed, errno %d\n",fd,(unsigned long long)size,errno); return -errno; }
    if (n>0) runtime_memory_note_write((uintptr_t)buffer,(uint64_t)n); /* and once the data is there */
    __atomic_add_fetch(&reads,1,__ATOMIC_RELAXED); __atomic_add_fetch(&bytes_read,(uint64_t)n,__ATOMIC_RELAXED);
    return n;
}
static int64_t do_pread(int fd,void *buffer,uint64_t size,int64_t offset) {
    const Pinned p=pin(fd);
    const int h=p.host;
    if (h<0) { errno=EBADF; note_read(fd,-1,buffer,size,offset,1,-1); return -EBADF; }
    runtime_memory_note_write((uintptr_t)buffer,size);
    void *guard=runtime_memory_io_begin((uintptr_t)buffer,size);
    touch_for_write(buffer,size);
    game_read_begin();
    ssize_t n=read_retrying(h,p.regular,buffer,size,offset,1);
    game_read_end();
    if (n<0 || (n>0 && (uint64_t)n<size)) note_read(fd,h,buffer,size,offset,1,n);
    runtime_memory_io_end(guard);
    const int err=errno;
    unpin(p);
    errno=err;
    if (n<0) { if (audio_trace()) printf("Audio trace: pread(fd %d, %llu @%lld) failed, errno %d\n",fd,(unsigned long long)size,(long long)offset,errno); return -errno; }
    if (n>0) runtime_memory_note_write((uintptr_t)buffer,(uint64_t)n); /* and once the data is there */
    __atomic_add_fetch(&reads,1,__ATOMIC_RELAXED); __atomic_add_fetch(&bytes_read,(uint64_t)n,__ATOMIC_RELAXED);
    return n;
}
/* Pages the GPU side keeps without access (data newer in VRAM, runtime_memory_trap reasons from
 * 16 up) would make the kernel's copy fail with EFAULT: a user-mode read of each page first goes
 * through the handler, which copies the data back. */
static void touch_for_read(const void *buffer,uint64_t size) {
    if (!size) return;
    uintptr_t p=(uintptr_t)buffer & ~(uintptr_t)4095, end=(uintptr_t)buffer+size;
    for (; p<end; p+=4096)
        (void)*(volatile const unsigned char *)(p<(uintptr_t)buffer ? (uintptr_t)buffer : p);
}
/* The game's panic text. Dantelion2's DL_PANIC prints "[Dantelion2 Panic] <file>(<line>)" and the message to the console (stdout/stderr, through the
 * guest's own libc and _write), then stores to address 0 on purpose. The text of the last panic is kept here (what a stop after it can say, see
 * runtime_panic_text): a write to fd 1 or 2 that holds the marker starts a capture, later writes add to it until the "core dump" line or the buffer is full. */
#define PANIC_MARK "[Dantelion2 Panic]"
#define PANIC_MAX 1536
static char panic_buf[PANIC_MAX];
static size_t panic_len;
static int panic_capturing;
static volatile int panic_lock;
static const char *find_text(const char *data,size_t size,const char *what) {
    const size_t n=strlen(what);
    for (size_t i=0; i+n<=size; ++i) if (data[i]==what[0] && !memcmp(data+i,what,n)) return data+i;
    return NULL;
}
static void panic_note_output(const char *data,size_t size) {
    if (!size) return;
    const char *mark=find_text(data,size,PANIC_MARK);
    if (!mark && !panic_capturing) return;
    while (__atomic_exchange_n(&panic_lock,1,__ATOMIC_ACQUIRE)) {}
    if (mark) { panic_len=0; panic_capturing=1; size-=(size_t)(mark-data); data=mark; }
    if (panic_capturing) {
        size_t room=PANIC_MAX-1-panic_len, take=size<room ? size : room;
        memcpy(panic_buf+panic_len,data,take);
        panic_len+=take;
        panic_buf[panic_len]=0;
        if (take<size || find_text(data,size,"core dump")) panic_capturing=0;
    }
    __atomic_store_n(&panic_lock,0,__ATOMIC_RELEASE);
}
/* The last panic text as one line (rules and the "core dump" line dropped, line breaks as " | "), or 0 when the game printed none. Safe to call from a
 * signal handler: it never blocks (a capture in progress makes it give up and return what it can). */
size_t runtime_panic_text(char *out,size_t size) {
    if (!size) return 0;
    out[0]=0;
    if (__atomic_exchange_n(&panic_lock,1,__ATOMIC_ACQUIRE)) return 0;
    size_t n=0;
    for (size_t i=0; i<panic_len && n+4<size;) {
        size_t e=i;
        while (e<panic_len && panic_buf[e]!='\n') ++e;
        size_t b=i, f=e;
        while (b<f && (panic_buf[b]==' ' || panic_buf[b]=='\r')) ++b;
        while (f>b && (panic_buf[f-1]==' ' || panic_buf[f-1]=='\r')) --f;
        int rule=f>b;
        for (size_t k=b; k<f && rule; ++k) if (panic_buf[k]!='-') rule=0;
        if (f>b && !rule && !find_text(panic_buf+b,f-b,"firing core dump")) {
            if (n) { memcpy(out+n," | ",3); n+=3; }
            size_t take=f-b<size-1-n ? f-b : size-1-n;
            memcpy(out+n,panic_buf+b,take);
            n+=take;
        }
        i=e+1;
    }
    out[n]=0;
    __atomic_store_n(&panic_lock,0,__ATOMIC_RELEASE);
    return n;
}
static int64_t do_write(int fd,const void *buffer,uint64_t size) {
    const Pinned p=pin_written(fd);
    if (p.host<0) return -EBADF;
    touch_for_read(buffer,size);
    if (fd==1 || fd==2) panic_note_output((const char *)buffer,size);
    ssize_t n=write(p.host,buffer,size);
    const int64_t result=n<0 ? -errno : n;
    unpin(p);
    if (n>=0) __atomic_add_fetch(&writes,1,__ATOMIC_RELAXED);
    return result;
}
static int64_t do_pwrite(int fd,const void *buffer,uint64_t size,int64_t offset) {
    const Pinned p=pin_written(fd);
    if (p.host<0) return -EBADF;
    touch_for_read(buffer,size);
    ssize_t n=pwrite(p.host,buffer,size,offset);
    const int64_t result=n<0 ? -errno : n;
    unpin(p);
    return result;
}
static int64_t do_lseek(int fd,int64_t offset,int whence) {
    const Pinned p=pin(fd);
    File *f=p.file;
    if (!f) return -EBADF; /* stdio too, as before */
    if (save_trace() && save_path(f->path)) printf("Save trace: lseek(fd %d, %lld, %d)\n",fd,(long long)offset,whence);
    int64_t result;
    if (whence<0 || whence>2) result=-EINVAL;
    else if (f->dir) {
        /* Directory offsets are entry indices for getdirentries. */
        if (whence==0 && offset>=0) { f->position=(size_t)offset; result=offset; }
        else result=-EINVAL;
    } else {
        off_t r=lseek(f->host,offset,whence);
        result=r<0 ? -errno : r;
    }
    unpin(p);
    return result;
}
static int64_t do_fstat(int fd,GuestStat *out) {
    const Pinned p=pin(fd);
    if (p.host<0) return -EBADF;
    if (save_trace() && p.file && save_path(p.file->path)) printf("Save trace: fstat(fd %d)\n",fd);
    struct stat s;
    int64_t result=!out ? -EFAULT : fstat(p.host,&s) ? -errno : 0;
    unpin(p);
    if (!result) convert_stat(&s,out);
    return result;
}
static int64_t do_stat(const char *guest,GuestStat *out) {
    char path[1024]; struct stat s;
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    if (save_path(guest)) current_copy(path,sizeof(path),0);
    if (!out) return -EFAULT;
    int r=stat(path,&s) ? -errno : 0;
    if (r==-ENOENT && !save_path(guest) && fix_case(path)) r=stat(path,&s) ? -errno : 0;
    if (save_trace() && save_path(guest)) printf("Save trace: stat(%s) -> %d, %lld bytes\n",guest,r,r ? -1LL : (long long)s.st_size);
    if (r) return r;
    convert_stat(&s,out); return 0;
}
static int64_t do_getdents(int fd,char *buffer,uint64_t size,int64_t *basep) {
    pthread_mutex_lock(&lock);
    File *f=get(fd);
    int64_t result=0;
    if (!f) result=-EBADF;
    else if (!f->dir) result=-EINVAL;
    else if (!buffer) result=-EFAULT;
    else if (size<512) result=-EINVAL;
    else {
        if (basep) *basep=(int64_t)f->position;
        uint64_t written=0;
        while (f->position<f->dir->count) {
            const char *name=f->dir->names+f->dir->offsets[f->position];
            size_t n=strlen(name); if (n>255) n=255;
            uint16_t reclen=(uint16_t)((8+n+1+7)&~(size_t)7);
            if (written+reclen>size) break;
            char *p=buffer+written;
            memset(p,0,reclen);
            uint32_t ino=(uint32_t)f->position+1;
            memcpy(p,&ino,4); memcpy(p+4,&reclen,2);
            p[6]=(char)f->dir->types[f->position]; p[7]=(char)n;
            memcpy(p+8,name,n);
            written+=reclen; ++f->position;
        }
        result=(int64_t)written;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static int64_t path_op(const char *guest,int op,int mode) {
    if (game_path(guest)) return -EROFS;
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    int r= op==0 ? mkdir(path,mode ? mode : 0755) : op==1 ? rmdir(path) : unlink(path);
    r=r ? -errno : 0;
    if (save_trace() && save_path(guest)) printf("Save trace: %s(%s) -> %d\n",op==0 ? "mkdir" : op==1 ? "rmdir" : "unlink",guest,r);
    return r;
}
static int64_t do_rename(const char *from,const char *to) {
    if (game_path(from) || game_path(to)) return -EROFS;
    char a[1024],b[1024];
    int e=translate(from,a,sizeof(a));
    if (!e) e=translate(to,b,sizeof(b));
    if (e) return -e;
    int r=rename(a,b) ? -errno : 0;
    if (save_trace() && (save_path(from) || save_path(to))) printf("Save trace: rename(%s, %s) -> %d\n",from,to,r);
    return r;
}
static int64_t do_ftruncate(int fd,int64_t length) {
    const Pinned p=pin_written(fd);
    if (p.host<0) return -EBADF;
    const int64_t result=ftruncate(p.host,length) ? -errno : 0;
    unpin(p);
    return result;
}
static int64_t do_truncate(const char *guest,int64_t length) {
    if (game_path(guest)) return -EROFS;
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    if (save_path(guest)) current_copy(path,sizeof(path),1);
    if (save_trace() && save_path(guest)) printf("Save trace: truncate(%s, %lld)\n",guest,(long long)length);
    return truncate(path,length) ? -errno : 0;
}
static int64_t do_fsync(int fd) {
    const Pinned p=pin(fd);
    if (p.host<0) return -EBADF;
    const int64_t result=fsync(p.host) ? -errno : 0;
    unpin(p);
    return result;
}
static int64_t do_access(const char *guest,int mode) {
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    if (save_path(guest)) current_copy(path,sizeof(path),0);
    int r=access(path,mode&7) ? -errno : 0;
    if (r==-ENOENT && !save_path(guest) && fix_case(path)) r=access(path,mode&7) ? -errno : 0;
    return r;
}

/* Convention adapters: sceKernel* -> Orbis error codes, POSIX -> -1 + errno. */
static int64_t sce(int64_t r) { return r<0 ? ERR(runtime_guest_errno((int)-r)) : r; }
static int64_t posix(int64_t r) { if (r<0) { *runtime_errno()=runtime_guest_errno((int)-r); return -1; } return r; }
#define PAIR(name,params,args) \
    static ABI int64_t sce_##name params { return sce(do_##name args); } \
    static ABI int64_t posix_##name params { return posix(do_##name args); }
PAIR(open,(const char *p,int f,int m),(p,f,m))
PAIR(close,(int fd),(fd))
PAIR(read,(int fd,void *b,uint64_t n),(fd,b,n))
PAIR(pread,(int fd,void *b,uint64_t n,int64_t o),(fd,b,n,o))
PAIR(write,(int fd,const void *b,uint64_t n),(fd,b,n))
PAIR(pwrite,(int fd,const void *b,uint64_t n,int64_t o),(fd,b,n,o))
PAIR(lseek,(int fd,int64_t o,int w),(fd,o,w))
PAIR(fstat,(int fd,GuestStat *s),(fd,s))
PAIR(stat,(const char *p,GuestStat *s),(p,s))
PAIR(getdents,(int fd,char *b,uint64_t n,int64_t *base),(fd,b,n,base))
PAIR(rename,(const char *a,const char *b),(a,b))
PAIR(ftruncate,(int fd,int64_t l),(fd,l))
PAIR(truncate,(const char *p,int64_t l),(p,l))
PAIR(fsync,(int fd),(fd))
static ABI int64_t posix_access(const char *p,int m) { return posix(do_access(p,m)); }
static ABI int64_t sce_mkdir(const char *p,int m) { return sce(path_op(p,0,m)); }
static ABI int64_t posix_mkdir(const char *p,int m) { return posix(path_op(p,0,m)); }
static ABI int64_t sce_rmdir(const char *p) { return sce(path_op(p,1,0)); }
static ABI int64_t posix_rmdir(const char *p) { return posix(path_op(p,1,0)); }
static ABI int64_t sce_unlink(const char *p) { return sce(path_op(p,2,0)); }
static ABI int64_t posix_unlink(const char *p) { return posix(path_op(p,2,0)); }
static ABI int32_t sce_check_reachability(const char *p) {
    GuestStat s; return (int32_t)sce(do_stat(p,&s));
}

static const RuntimeExport exports[]={
    {"sceKernelOpen",sce_open}, {"open",posix_open}, {"_open",posix_open},
    {"sceKernelClose",sce_close}, {"close",posix_close}, {"_close",posix_close},
    {"sceKernelRead",sce_read}, {"read",posix_read}, {"_read",posix_read},
    {"sceKernelPread",sce_pread}, {"pread",posix_pread},
    {"sceKernelWrite",sce_write}, {"write",posix_write}, {"_write",posix_write},
    {"sceKernelPwrite",sce_pwrite}, {"pwrite",posix_pwrite},
    {"sceKernelLseek",sce_lseek}, {"lseek",posix_lseek},
    {"sceKernelFstat",sce_fstat}, {"fstat",posix_fstat},
    {"sceKernelStat",sce_stat}, {"stat",posix_stat},
    {"sceKernelGetdirentries",sce_getdents}, {"getdirentries",posix_getdents},
    {"sceKernelRename",sce_rename}, {"rename",posix_rename},
    {"sceKernelFtruncate",sce_ftruncate}, {"ftruncate",posix_ftruncate},
    {"sceKernelTruncate",sce_truncate}, {"truncate",posix_truncate},
    {"sceKernelFsync",sce_fsync}, {"fsync",posix_fsync},
    {"access",posix_access}, {"sceKernelCheckReachability",sce_check_reachability},
    {"sceKernelMkdir",sce_mkdir}, {"mkdir",posix_mkdir},
    {"sceKernelRmdir",sce_rmdir}, {"rmdir",posix_rmdir},
    {"sceKernelUnlink",sce_unlink}, {"unlink",posix_unlink},
};
uintptr_t runtime_file_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
/* Host-side helpers for other modules (e.g. SaveData, Fios). */
int64_t runtime_file_open(const char *p,int f,int m) { return do_open(p,f,m); }
int64_t runtime_file_close(int fd) { return do_close(fd); }
int64_t runtime_file_read(int fd,void *b,uint64_t n) { return do_read(fd,b,n); }
int64_t runtime_file_pread(int fd,void *b,uint64_t n,int64_t o) { return do_pread(fd,b,n,o); }
int64_t runtime_file_write(int fd,const void *b,uint64_t n) { return do_write(fd,b,n); }
int64_t runtime_file_lseek(int fd,int64_t o,int w) { return do_lseek(fd,o,w); }
int64_t runtime_file_stat(const char *p,void *s) { return do_stat(p,s); }
int64_t runtime_file_fstat(int fd,void *s) { return do_fstat(fd,s); }
int64_t runtime_file_getdents(int fd,char *b,uint64_t n,int64_t *base) { return do_getdents(fd,b,n,base); }
int runtime_file_translate(const char *guest,char *out,size_t size) { return translate(guest,out,size); }
void runtime_file_report(void) {
    printf("Runtime: files opened=%zu, reads=%zu (%llu bytes), writes=%zu, not found=%zu, failed reads=%zu, short reads=%zu\n",
           opens,reads,(unsigned long long)bytes_read,writes,missing,failed_reads,short_reads);
    if (__atomic_load_n(&ra_folders,__ATOMIC_RELAXED) || __atomic_load_n(&ra_skipped_memory,__ATOMIC_RELAXED))
        printf("Runtime: map read-ahead folders=%llu, files=%llu, bytes=%llu, stopped for low memory=%llu\n",
               (unsigned long long)__atomic_load_n(&ra_folders,__ATOMIC_RELAXED),(unsigned long long)__atomic_load_n(&ra_files,__ATOMIC_RELAXED),
               (unsigned long long)__atomic_load_n(&ra_bytes,__ATOMIC_RELAXED),(unsigned long long)__atomic_load_n(&ra_skipped_memory,__ATOMIC_RELAXED));
}
#else
uintptr_t runtime_file_resolve(const char *name) { (void)name; return 0; }
void runtime_file_report(void) {}
void runtime_file_configure(const char *a,const char *u) { (void)a; (void)u; }
size_t runtime_panic_text(char *out,size_t size) { if (size) out[0]=0; return 0; }
#endif
