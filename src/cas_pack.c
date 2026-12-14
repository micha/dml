#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#include <windows.h>
#define pack_seek _fseeki64
#define pack_tell _ftelli64
#define pack_sync _commit
#define pack_fileno _fileno
#else
#include <unistd.h>
#include <fcntl.h>
#define pack_seek fseeko
#define pack_tell ftello
#define pack_sync fsync
#define pack_fileno fileno
#endif
#include "cas_pack_internal.h"
#include "fs_identity.h"
#include "commit_graph.h"
#include "encoding.h"
#include "service_internal.h"
#include "sha256.h"

/* One private implementation, no vendor symbols or default heap allocator. */
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#define MINIZ_EXPORT static
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_ARCHIVE_WRITING_APIS
#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_MALLOC
#include "../vendor/miniz/miniz.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#ifndef DML_CAS_PACK_TEST
static int pack_install_noreplace(const char *source,const char *destination) {
#ifdef _WIN32
  if (MoveFileExA(source,destination,MOVEFILE_WRITE_THROUGH)) return 0;
  errno=EIO; return -1;
#else
  return link(source,destination);
#endif
}
#endif
/* Compile-time replacements exist only in the separate test subject. */
#ifdef DML_CAS_PACK_TEST
#include "../tests/cas_pack_faults.h"
#endif
#define PACK_MAX (UINT64_C(1) << 31)
#ifndef DML_CAS_PACK_TAIL_MAX
#define DML_CAS_PACK_TAIL_MAX (UINT64_C(64) << 20)
#endif
#ifndef DML_CAS_PACK_INDEX_MAX
#define DML_CAS_PACK_INDEX_MAX (UINT64_C(64) << 20)
#endif
#define TAIL_MAX DML_CAS_PACK_TAIL_MAX
#define INDEX_MAX DML_CAS_PACK_INDEX_MAX
#define RECORD_MAX (16u << 20)
#define FRAME_MAX (RECORD_MAX + 24u)
#define CHUNK_MAX (256u << 10)
#define LARGE_MIN (1u << 20)
#define SMALL_MAX (16u << 20)
#define COUNT_MAX UINT64_C(16777216)
#define BLOCK 65536u
#define CODEC_HEAP (2u << 20)

typedef struct { uint8_t wire[36]; uint8_t seen, error_datum; } pack_row;
struct dml_cas_pack_index {
  dml_commit_graph graph;
  dml_cas_pack_info info;
};
typedef dml_service_code (*pack_sink)(void *, const uint8_t *, size_t, dml_service_error *);
static dml_service_code fail(dml_service_error *e, dml_service_code code, const char *s) {
  return dml_service_fail(e, code,
      code == DML_SERVICE_RESOURCE_ERROR ? DML_OUT_OF_MEMORY :
      code == DML_SERVICE_INTEGRITY_ERROR ? DML_INTEGRITY_ERROR : DML_OK,
      0, "cas.pack", s);
}
static dml_service_code io(dml_service_error *e, const char *s) {
  return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR, DML_STORAGE_ERROR,
      errno, "cas.pack.io", s);
}
static dml_service_code disk(dml_service_error *e, int n) {
  return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR,
      n == MDB_MAP_FULL ? DML_MAP_FULL : n == ENOMEM ? DML_OUT_OF_MEMORY : DML_STORAGE_ERROR,
      n, "cas.pack.scratch", "private index operation failed");
}
static bool overlap(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !b || !an || !bn) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y-x < an : x-y < bn;
}
static bool zero(const void *p, size_t n) {
  const uint8_t *b = p;
  for (size_t i = 0; i < n; i++) if (b[i]) return false;
  return true;
}
static size_t pathlen(const char *p) { return p ? strlen(p)+1 : 0; }
static bool path_alias(const char *p, const void *v, size_t n) { return overlap(p,pathlen(p),v,n); }
static bool valid_type(uint32_t t) { return t >= DML_REC_DATUM && t <= DML_REC_COMMIT; }
static dml_service_code descriptor(const dml_cas_pack_info *p, bool chunks, dml_service_error *e) {
  if (!p) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"pack descriptor required");
  if (p->size <= 56 || p->size > PACK_MAX || p->index_offset < 12 ||
      p->index_offset > p->size-44 || p->size-p->index_offset > TAIL_MAX ||
      !p->records || p->records > COUNT_MAX || p->records > INDEX_MAX/36 ||
      p->chunks > p->records || (chunks && !p->chunks))
    return fail(e,DML_SERVICE_INVALID_BOUNDS,"pack descriptor bounds");
  return DML_SERVICE_OK;
}
static void secondary(dml_service_error *e, dml_service_code *s, int n, const char *detail) {
  if (!*s) *s = dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,n,"cas.pack.cleanup",detail);
  else if (e && !e->cleanup_native_code) {
    e->cleanup_native_code = n;
    snprintf(e->cleanup_detail,sizeof(e->cleanup_detail),"%s",detail);
  }
}
static void close_file(FILE **f, dml_service_code *s, dml_service_error *e) {
  if (*f && fclose(*f)) secondary(e,s,errno,"closing pack file failed");
  *f = NULL;
}
static void remove_owned(const char *p, dml_service_code *s, dml_service_error *e) {
  if (p && remove(p) && errno != ENOENT) secondary(e,s,errno,"removing owned pack file failed");
}
static void graph_close(dml_commit_graph *g, dml_service_code *s, dml_service_error *e) {
  dml_service_error cleanup={0};
  int n = dml_graph_close(g,&cleanup);
  if (n) secondary(e,s,n,cleanup.cleanup_detail[0]?cleanup.cleanup_detail:"scratch cleanup failed");
}
static char *join(const char *a, const char *b) {
  size_t n = strlen(a), m = strlen(b);
  if (n > SIZE_MAX-m-2) return NULL;
  char *p = malloc(n+m+2);
  if (p) { memcpy(p,a,n); p[n]='/'; memcpy(p+n+1,b,m+1); }
  return p;
}
/* Caller-state installation never follows a planted source/destination link.
 * Convert the independently checked OS handle, not the pathname, into stdio. */
static dml_service_code checked_file_open(const char *path,bool optional,FILE **out,
    dml_fs_metadata *metadata,bool *found,dml_service_error *e) {
  dml_fs_handle directory; dml_fs_init(&directory);
#ifdef _WIN32
  dml_fs_file file={INVALID_HANDLE_VALUE};
#else
  dml_fs_file file={-1};
#endif
  size_t n=strlen(path);char *parent=malloc(n+2);FILE *opened=NULL;
  dml_service_code s=parent?DML_SERVICE_OK:fail(e,DML_SERVICE_RESOURCE_ERROR,"checked pack path allocation failed");
  const char *name=path;
  if (!s) {
    memcpy(parent,path,n+1);char *slash=strrchr(parent,'/');
#ifdef _WIN32
    char *back=strrchr(parent,'\\');if(back&&(!slash||back>slash))slash=back;
#endif
    if (slash) { name=path+(slash-parent)+1; if(slash==parent)slash[1]=0;else *slash=0; }
    else {parent[0]='.';parent[1]=0;}
    if (!*name) s=fail(e,DML_SERVICE_INVALID_ARGUMENT,"checked pack filename required");
  }
  if (!s) s=dml_fs_open(parent,false,&directory,e);
  bool present=false;dml_fs_metadata info={0};
  if (!s) {
    s=dml_fs_stat(&directory,name,&info,e);
    if(s==DML_SERVICE_NOT_FOUND&&optional) {s=DML_SERVICE_OK;dml_service_error_clear(e);}
    else if(!s)present=true;
  }
  if (!s&&present&&(info.type!=DML_FS_FILE||info.links!=1)) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"pack must be a private regular single-link file");
  if (!s&&present) s=dml_fs_file_open(&directory,name,&info,&file,e);
  if (!s&&present) {
#ifdef _WIN32
    int fd=_open_osfhandle((intptr_t)file.native,_O_RDONLY|_O_BINARY);
    if(fd>=0) {
      file.native=INVALID_HANDLE_VALUE;opened=_fdopen(fd,"rb");
      if(!opened) {s=io(e,"converting checked pack handle failed");if(_close(fd))secondary(e,&s,errno,"closing converted pack descriptor failed");}
    }
#else
    opened=fdopen(file.native,"rb");if(opened)file.native=-1;
#endif
    if(!opened&&!s)s=io(e,"converting checked pack handle failed");
  }
  dml_service_error cleanup={0};dml_service_code closed=dml_fs_file_close_checked(&file,&cleanup);
  if(closed) {if(!s){s=closed;if(e)*e=cleanup;}else secondary(e,&s,cleanup.native_code,"closing checked pack handle failed");}
  memset(&cleanup,0,sizeof(cleanup));closed=dml_fs_close_checked(&directory,&cleanup);
  if(closed) {if(!s){s=closed;if(e)*e=cleanup;}else secondary(e,&s,cleanup.native_code,"closing checked pack parent failed");}
  if(s)close_file(&opened,&s,e);
  else {*out=opened;*metadata=info;*found=present;}
  free(parent);return s;
}
static dml_service_code checked_file_same(FILE *file,const dml_fs_metadata *before,dml_service_error *e) {
#ifdef _WIN32
  dml_fs_file borrowed={(HANDLE)_get_osfhandle(pack_fileno(file))};
#else
  dml_fs_file borrowed={pack_fileno(file)};
#endif
  dml_fs_metadata after={0};dml_service_code s=dml_fs_file_info(&borrowed,&after,e);
  if(!s&&!dml_fs_same(before,&after))s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"pack file identity changed during verification");
  return s;
}
static dml_service_code read_exact(FILE *f, void *p, size_t n, dml_service_error *e) {
  if (fread(p,1,n,f) == n) return DML_SERVICE_OK;
  return ferror(f) ? io(e,"reading pack file failed") : fail(e,DML_SERVICE_PROTOCOL_ERROR,"truncated pack file");
}
static dml_service_code write_exact(FILE *f, const void *p, size_t n, dml_service_error *e) {
  return fwrite(p,1,n,f) == n ? DML_SERVICE_OK : io(e,"writing pack file failed");
}
static dml_service_code seek_to(FILE *f, uint64_t n, dml_service_error *e) {
  if (n > INT64_MAX) return fail(e,DML_SERVICE_INVALID_BOUNDS,"file offset overflow");
  return pack_seek(f,(int64_t)n,SEEK_SET) ? io(e,"seeking pack file failed") : DML_SERVICE_OK;
}
static dml_service_code file_size(FILE *f, uint64_t *n, dml_service_error *e) {
  if (pack_seek(f,0,SEEK_END)) return io(e,"seeking file end failed");
  int64_t pos = pack_tell(f);
  if (pos < 0) return io(e,"telling file size failed");
  *n = (uint64_t)pos;
  return seek_to(f,0,e);
}
static dml_service_code sync_file(FILE *f, dml_service_error *e) {
  return fflush(f) || pack_sync(pack_fileno(f)) ? io(e,"flushing pack file failed") : DML_SERVICE_OK;
}
static dml_service_code sync_parent(const char *path, dml_service_error *e) {
#ifdef _WIN32
  (void)path; (void)e;
  return DML_SERVICE_OK;
#else
  char *p = malloc(strlen(path)+1);
  if (!p) return fail(e,DML_SERVICE_RESOURCE_ERROR,"parent path allocation failed");
  strcpy(p,path); char *slash = strrchr(p,'/');
  if (slash) { if (slash==p) slash[1]=0; else *slash=0; }
  else { p[0]='.'; p[1]=0; }
  int fd = open(p,O_RDONLY | O_DIRECTORY); free(p);
  if (fd < 0) return io(e,"opening pack parent failed");
  dml_service_code s = DML_SERVICE_OK;
  if (pack_sync(fd) && errno != EINVAL && errno != ENOTSUP) s=io(e,"syncing pack parent failed");
  if (close(fd)) secondary(e,&s,errno,"closing pack parent failed");
  return s;
#endif
}
static dml_service_code hash_span(FILE *f, uint64_t start, uint64_t len, uint8_t digest[32], dml_service_error *e) {
  dml_service_code s=seek_to(f,start,e); uint8_t b[BLOCK];
  dml_sha256_context h; dml_sha256_init(&h);
  while (!s && len) {
    size_t n=len>sizeof(b)?sizeof(b):(size_t)len;
    s=read_exact(f,b,n,e); if (!s) dml_sha256_update(&h,b,n); len-=n;
  }
  if (!s) dml_sha256_final(&h,digest);
  return s;
}
static dml_service_code copy_span(FILE *in, FILE *out, uint64_t len, dml_service_error *e) {
  uint8_t b[BLOCK]; dml_service_code s=DML_SERVICE_OK;
  while (!s && len) {
    size_t n=len>sizeof(b)?sizeof(b):(size_t)len;
    s=read_exact(in,b,n,e); if (!s) s=write_exact(out,b,n,e); len-=n;
  }
  return s;
}

/* Miniz requests only bounded stream state. Track allocation sizes explicitly
 * so failure paths, including a partially initialized stream, remain balanced. */
typedef struct { size_t used; } codec_heap;
typedef union { max_align_t align; size_t n; } allocation_header;
static void *codec_alloc(void *opaque, size_t items, size_t size) {
  codec_heap *h=opaque;
  if (!items || !size || items > SIZE_MAX/size) return NULL;
  size_t n=items*size;
  if (n > CODEC_HEAP-h->used || n > SIZE_MAX-sizeof(allocation_header)) return NULL;
  allocation_header *p=malloc(sizeof(*p)+n);
  if (!p) return NULL;
  p->n=n; h->used+=n; return p+1;
}
static void codec_free(void *opaque, void *p) {
  if (!p) return;
  allocation_header *b=(allocation_header *)p-1;
  ((codec_heap *)opaque)->used-=b->n; free(b);
}
static dml_service_code decode(FILE *f, uint32_t stored, uint64_t raw,
    uint32_t codec, pack_sink sink, void *ctx, dml_service_error *e) {
  if (codec>1) return fail(e,DML_SERVICE_UNSUPPORTED_PROFILE,"unsupported compression codec");
  if (!stored || !raw || (codec==0 && stored!=raw) || (codec==1 && stored>=raw))
    return fail(e,DML_SERVICE_PROTOCOL_ERROR,"invalid compressed section lengths");
  uint8_t in[BLOCK],out[BLOCK]; uint64_t remaining=stored,total=0;
  dml_service_code s=DML_SERVICE_OK;
  if (!codec) {
    while (!s && remaining) {
      size_t n=remaining>BLOCK?BLOCK:(size_t)remaining;
      s=read_exact(f,in,n,e); if (!s) s=sink(ctx,in,n,e); remaining-=n;
    }
    return s;
  }
  codec_heap heap={0}; mz_stream z={0}; z.zalloc=codec_alloc; z.zfree=codec_free; z.opaque=&heap;
  int result=mz_inflateInit(&z);
  if (result!=MZ_OK) return fail(e,DML_SERVICE_RESOURCE_ERROR,"inflate state allocation failed");
  do {
    if (!z.avail_in && remaining) {
      size_t n=remaining>BLOCK?BLOCK:(size_t)remaining;
      s=read_exact(f,in,n,e); if (s) break;
      z.next_in=in; z.avail_in=(unsigned)n; remaining-=n;
    }
    /* The extra byte detects an output-length lie without trusting its size. */
    size_t capacity=raw-total>=BLOCK?BLOCK:(size_t)(raw-total)+1;
    z.next_out=out; z.avail_out=(unsigned)capacity;
    unsigned before=z.avail_in;
    result=mz_inflate(&z,MZ_NO_FLUSH);
    size_t n=capacity-z.avail_out;
    if (n>raw-total) { s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"decoded section exceeds declared length"); break; }
    if (n) { s=sink(ctx,out,n,e); total+=n; }
    if (s) break;
    if (result==MZ_STREAM_END) {
      if (total!=raw || remaining || z.avail_in) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"stream length or trailing compressed bytes");
      break;
    }
    if (result!=MZ_OK || (!n && before==z.avail_in)) {
      s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"invalid or incomplete RFC1950 stream"); break;
    }
  } while (!s);
  mz_inflateEnd(&z);
  return s;
}
static dml_service_code compress_file(FILE *in, FILE *out, uint64_t raw,
    uint64_t *stored, dml_service_error *e) {
  codec_heap heap={0}; mz_stream z={0}; z.zalloc=codec_alloc; z.zfree=codec_free; z.opaque=&heap;
  if (mz_deflateInit(&z,6)!=MZ_OK) return fail(e,DML_SERVICE_RESOURCE_ERROR,"deflate state allocation failed");
  uint8_t ib[BLOCK],ob[BLOCK]; uint64_t left=raw,total=0;
  dml_service_code s=seek_to(in,0,e); int result=MZ_OK;
  while (!s && result!=MZ_STREAM_END) {
    if (!z.avail_in && left) {
      size_t n=left>BLOCK?BLOCK:(size_t)left;
      s=read_exact(in,ib,n,e); if (s) break;
      z.next_in=ib; z.avail_in=(unsigned)n; left-=n;
    }
    z.next_out=ob; z.avail_out=sizeof(ob);
    result=mz_deflate(&z,left?MZ_NO_FLUSH:MZ_FINISH);
    if (result!=MZ_OK && result!=MZ_STREAM_END) { s=fail(e,DML_SERVICE_RESOURCE_ERROR,"deflate stream failure"); break; }
    size_t n=sizeof(ob)-z.avail_out;
    if (total>TAIL_MAX+BLOCK-n) { s=fail(e,DML_SERVICE_INVALID_BOUNDS,"compressed index limit"); break; }
    s=write_exact(out,ob,n,e); total+=n;
  }
  mz_deflateEnd(&z);
  if (!s) *stored=total;
  return s;
}
typedef struct { uint8_t *data; size_t used,limit; } memory_sink;
static dml_service_code memory_write(void *p,const uint8_t *b,size_t n,dml_service_error *e) {
  memory_sink *m=p;
  if (n>m->limit-m->used) return fail(e,DML_SERVICE_INTEGRITY_ERROR,"decoded chunk overflow");
  memcpy(m->data+m->used,b,n); m->used+=n; return DML_SERVICE_OK;
}

static void row_key(uint8_t key[18],uint8_t family,const uint8_t wire[36]) {
  key[0]=family; key[1]=(uint8_t)dml_read_u16_le(wire); memcpy(key+2,wire+4,16);
}
static void ordinal_key(uint8_t key[9],uint64_t n) { key[0]='n'; dml_write_u64_le(key+1,n); }
static dml_service_code ensure_txn(dml_commit_graph *g,dml_service_error *e) {
  if (g->txn) return DML_SERVICE_OK;
  int n=mdb_txn_begin(g->env,NULL,0,&g->txn);
  return n?disk(e,n):DML_SERVICE_OK;
}
static dml_service_code put(dml_commit_graph *g,const void *k,size_t kn,const void *v,size_t vn,dml_service_error *e) {
  dml_service_code s=ensure_txn(g,e); if (s) return s;
  MDB_val key={kn,(void *)k},value={vn,(void *)v},previous;
  int n=mdb_get(g->txn,g->dbi,&key,&previous);
  bool fresh=n==MDB_NOTFOUND;
  if (n && !fresh) return disk(e,n);
  if (fresh && g->pending>=COUNT_MAX) return fail(e,DML_SERVICE_INVALID_BOUNDS,"scratch entry ceiling");
  n=mdb_put(g->txn,g->dbi,&key,&value,0);
  if (n) return disk(e,n);
  if (fresh) g->pending++;
  return ++g->dirty>=256?dml_graph_flush(g,e):DML_SERVICE_OK;
}
static dml_service_code open_graph(dml_commit_graph *g,const char *parent,dml_service_error *e) {
  dml_service_code s=dml_graph_open_at(g,parent,"dml-pack-",e);
#ifdef DML_CAS_PACK_MAP_SIZE
  if (!s) {
    mdb_txn_abort(g->txn); g->txn=NULL;
    int n=mdb_env_set_mapsize(g->env,(size_t)DML_CAS_PACK_MAP_SIZE);
    if (n) s=disk(e,n);
  }
#endif
  return s;
}
static void entry_encode(uint8_t wire[36],const dml_cas_pack_entry *p) {
  memset(wire,0,36); dml_write_u16_le(wire,p->type); memcpy(wire+4,p->id.bytes,16);
  dml_write_u64_le(wire+20,p->chunk_offset); dml_write_u32_le(wire+28,p->offset_in_chunk); dml_write_u32_le(wire+32,p->frame_len);
}
static dml_cas_pack_entry entry_decode(const uint8_t wire[36]) {
  dml_cas_pack_entry p={0}; p.type=(dml_record_type)dml_read_u16_le(wire);
  memcpy(p.id.bytes,wire+4,16); p.chunk_offset=dml_read_u64_le(wire+20);
  p.offset_in_chunk=dml_read_u32_le(wire+28); p.frame_len=dml_read_u32_le(wire+32); return p;
}
typedef struct {
  dml_cas_pack_index *index;
  uint8_t partial[36],previous[18];
  size_t used; uint32_t count;
} index_sink;
static dml_service_code index_write(void *ctx,const uint8_t *b,size_t n,dml_service_error *e) {
  index_sink *s=ctx;
  while (n) {
    size_t take=36-s->used; if (take>n) take=n;
    memcpy(s->partial+s->used,b,take); s->used+=take; b+=take; n-=take;
    if (s->used!=36) continue;
    dml_cas_pack_entry p=entry_decode(s->partial); uint8_t key[18]; row_key(key,'i',s->partial);
    if (!valid_type(p.type) || dml_read_u16_le(s->partial+2) ||
        p.chunk_offset<12 || p.chunk_offset>s->index->info.index_offset-12 ||
        p.frame_len<44 || p.frame_len>FRAME_MAX || p.offset_in_chunk>FRAME_MAX-p.frame_len ||
        (s->count && memcmp(s->previous,key,sizeof(key))>=0) || s->count>=s->index->info.records)
      return fail(e,DML_SERVICE_PROTOCOL_ERROR,"invalid, duplicate or unsorted index entry");
    pack_row row={0}; memcpy(row.wire,s->partial,36);
    dml_service_code code=put(&s->index->graph,key,sizeof(key),&row,sizeof(row),e);
    uint8_t ordinal[9]; ordinal_key(ordinal,s->count);
    if (!code) code=put(&s->index->graph,ordinal,sizeof(ordinal),s->partial,36,e);
    if (code) return code;
    memcpy(s->previous,key,sizeof(key)); s->count++; s->used=0;
  }
  return DML_SERVICE_OK;
}
static dml_service_code read_footer(FILE *f,uint64_t start,const dml_cas_pack_info *expected,
    dml_cas_pack_info *actual,dml_service_error *e) {
  uint8_t footer[32]; dml_service_code s=seek_to(f,start,e);
  if (!s) s=read_exact(f,footer,sizeof(footer),e);
  if (s) return s;
  if (memcmp(footer,"DMLK",4)) return fail(e,DML_SERVICE_PROTOCOL_ERROR,"wrong pack footer magic");
  if (dml_read_u32_le(footer+4)!=1) return fail(e,DML_SERVICE_UNSUPPORTED_PROFILE,"unsupported pack footer version");
  uint64_t offset=dml_read_u64_le(footer+8),bytes=dml_read_u64_le(footer+16);
  uint32_t records=dml_read_u32_le(footer+24),chunks=dml_read_u32_le(footer+28);
  if (offset!=expected->index_offset || bytes!=expected->size-offset || records!=expected->records ||
      !chunks || chunks>records || (expected->chunks && expected->chunks!=chunks))
    return fail(e,DML_SERVICE_INTEGRITY_ERROR,"footer differs from pack descriptor");
  *actual=*expected; actual->chunks=chunks; return DML_SERVICE_OK;
}
static dml_service_code load_index(FILE *f,uint64_t start,const dml_cas_pack_info *expected,
    dml_cas_pack_index *index,dml_service_error *e) {
  uint64_t tail=expected->size-expected->index_offset;
  uint8_t digest[32],header[12];
  dml_service_code s=hash_span(f,start,tail,digest,e);
  if (!s && memcmp(digest,expected->index_sha256,32)) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"index tail SHA256 mismatch");
  if (!s) s=read_footer(f,start+tail-32,expected,&index->info,e);
  if (!s) s=seek_to(f,start,e);
  if (!s) s=read_exact(f,header,12,e);
  uint32_t stored=s?0:dml_read_u32_le(header+4);
  if (!s && (dml_read_u32_le(header+8)!=expected->records || stored!=tail-44))
    s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"index header length/count mismatch");
  index_sink sink={.index=index};
  if (!s) s=decode(f,stored,(uint64_t)expected->records*36,dml_read_u32_le(header),index_write,&sink,e);
  if (!s && (sink.used || sink.count!=expected->records)) s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"incomplete index entries");
  return s;
}

/* Check every direct edge using the public checked dependency cursor. An index
 * contains all internal targets during validation. Build records unresolved
 * targets separately, so a later internal target is rejected, not mistaken for
 * an external dependency. */
static dml_service_code dependencies(dml_commit_graph *g,const uint8_t *record,size_t len,
    bool building,uint64_t *edges,dml_service_error *e) {
  dml_error cause={0}; dml_dependency_cursor *cursor=NULL;
  dml_status status=dml_dependencies_open((dml_bytes){record,len},&cursor,&cause);
  if (status) return dml_service_from_core(e,&cause,"cas.pack.record",true);
  dml_service_code s=DML_SERVICE_OK; bool found=false;
  dml_record_type dep_type=0; dml_object_id dep_id={0};
  bool error_node=dml_read_u16_le(record+6)==DML_REC_NODE && dml_read_u32_le(record+20)==DML_NODE_ERROR;
  while (!s) {
    status=dml_dependencies_next(cursor,&found,&dep_type,&dep_id,&cause);
    if (status) { s=dml_service_from_core(e,&cause,"cas.pack.record",true); break; }
    if (!found) break;
    if (*edges>=COUNT_MAX) { s=fail(e,DML_SERVICE_INVALID_BOUNDS,"pack graph edge limit"); break; }
    (*edges)++;
    uint8_t key[18]; key[0]='i'; key[1]=(uint8_t)dep_type; memcpy(key+2,dep_id.bytes,16);
    pack_row row={0}; bool present=false;
    s=dml_graph_get(g,key,sizeof(key),&row,sizeof(row),&present,e);
    if (s) break;
    if (present && (!row.seen || (error_node && dep_type==DML_REC_DATUM && !row.error_datum)))
      s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"internal forward edge or wrong ERROR datum");
    else if (!present && building) {
      key[0]='r'; uint8_t pending=1; s=put(g,key,sizeof(key),&pending,1,e);
    }
  }
  dml_dependencies_close(cursor); return s;
}
static dml_service_code frame_check(dml_commit_graph *g,const uint8_t *frame,size_t len,
    uint64_t chunk,uint32_t offset,bool building,uint64_t *edges,dml_service_error *e) {
  if (len<44 || !valid_type(dml_read_u16_le(frame)) || dml_read_u16_le(frame+2) ||
      dml_read_u32_le(frame+4)!=len-24 || len>FRAME_MAX)
    return fail(e,DML_SERVICE_PROTOCOL_ERROR,"invalid record frame");
  dml_record_type type=(dml_record_type)dml_read_u16_le(frame);
  if (dml_read_u16_le(frame+30)!=type) return fail(e,DML_SERVICE_INTEGRITY_ERROR,"frame and packed type mismatch");
  dml_object_id id={0}; dml_error cause={0};
  dml_status status=type==DML_REC_DATUM?dml_datum_id(frame+24,len-24,&id,&cause):
      dml_object_id_compute(frame+24,len-24,&id,&cause);
  if (status) return dml_service_from_core(e,&cause,"cas.pack.record",true);
  if (memcmp(id.bytes,frame+8,16)) return fail(e,DML_SERVICE_INTEGRITY_ERROR,"frame typed ID mismatch");
  dml_cas_pack_entry entry={type,id,chunk,offset,(uint32_t)len};
  pack_row row={0}; entry_encode(row.wire,&entry); uint8_t key[18]; row_key(key,'i',row.wire);
  pack_row old={0}; bool present=false;
  dml_service_code s=dml_graph_get(g,key,sizeof(key),&old,sizeof(old),&present,e);
  if (!s && building && present) s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"duplicate typed ID");
  if (!s && !building && (!present || old.seen || memcmp(old.wire,row.wire,36)))
    s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"frame differs from exact index boundary");
  if (!s && building) {
    key[0]='r'; uint8_t pending=0; bool referenced=false;
    s=dml_graph_get(g,key,sizeof(key),&pending,1,&referenced,e); key[0]='i';
    if (!s && referenced) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"internal forward dependency");
  }
  /* An unseen own row makes self edges reject just like other forward edges. */
  if (!s && building) s=put(g,key,sizeof(key),&row,sizeof(row),e);
  if (!s) s=dependencies(g,frame+24,len-24,building,edges,e);
  if (!s) {
    row.seen=1; row.error_datum=type==DML_REC_DATUM && dml_read_u32_le(frame+44)==DML_DATUM_ERROR;
    s=put(g,key,sizeof(key),&row,sizeof(row),e);
  }
  return s;
}

static bool common_alias(const char *path,const char *parent,const dml_cas_pack_info *p,
    const void *out,size_t n,dml_service_error *e) {
  return overlap(p,p?sizeof(*p):0,out,n) || overlap(p,p?sizeof(*p):0,e,sizeof(*e)) ||
      overlap(out,n,e,sizeof(*e)) || path_alias(path,out,n) || path_alias(path,e,sizeof(*e)) ||
      path_alias(parent,out,n) || path_alias(parent,e,sizeof(*e)) ||
      path_alias(path,p,p?sizeof(*p):0) || path_alias(parent,p,p?sizeof(*p):0);
}
static void index_destroy(dml_cas_pack_index *p,dml_service_code *s,dml_service_error *e) {
  if (!p) return;
  graph_close(&p->graph,s,e); free(p);
}
dml_service_code dml_cas_pack_index_open(const char *path,const dml_cas_pack_info *expected,
    const char *parent,dml_cas_pack_index **out,dml_service_error *e) {
  if (common_alias(path,parent,expected,out,sizeof(*out),e)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!path || !*path || !out || *out || (parent && !*parent)) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"fresh index output and paths required");
  dml_service_code s=descriptor(expected,false,e); FILE *f=NULL; dml_cas_pack_index *p=NULL;
  if (!s) { f=fopen(path,"rb"); if (!f) s=io(e,"opening index tail failed"); }
  uint64_t size=0;
  if (!s) s=file_size(f,&size,e);
  if (!s && size!=expected->size-expected->index_offset) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"index tail size mismatch");
  if (!s) { p=calloc(1,sizeof(*p)); if (!p) s=fail(e,DML_SERVICE_RESOURCE_ERROR,"index handle allocation failed"); }
  if (!s) s=open_graph(&p->graph,parent,e);
  if (!s) s=load_index(f,0,expected,p,e);
  if (!s) s=dml_graph_flush(&p->graph,e);
  close_file(&f,&s,e);
  if (s) index_destroy(p,&s,e);
  else { *out=p; dml_service_error_clear(e); }
  return s;
}
dml_service_code dml_cas_pack_index_next(dml_cas_pack_index *p,uint64_t *position,
    dml_cas_pack_entry *out,bool *found,dml_service_error *e) {
  if (overlap(p,p?sizeof(*p):0,position,sizeof(*position)) || overlap(p,p?sizeof(*p):0,out,sizeof(*out)) ||
      overlap(p,p?sizeof(*p):0,found,sizeof(*found)) || overlap(p,p?sizeof(*p):0,e,sizeof(*e)) ||
      overlap(position,sizeof(*position),out,sizeof(*out)) || overlap(position,sizeof(*position),found,sizeof(*found)) ||
      overlap(position,sizeof(*position),e,sizeof(*e)) || overlap(out,sizeof(*out),found,sizeof(*found)) ||
      overlap(out,sizeof(*out),e,sizeof(*e)) || overlap(found,sizeof(*found),e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || !position || !out || !found) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"index iteration operands required");
  if (*position>p->info.records) return fail(e,DML_SERVICE_INVALID_BOUNDS,"index position outside rows");
  if (*position==p->info.records) { *found=false; dml_service_error_clear(e); return DML_SERVICE_OK; }
  uint8_t key[9],wire[36]; ordinal_key(key,*position); bool present=false;
  dml_service_code s=dml_graph_get(&p->graph,key,sizeof(key),wire,36,&present,e);
  if (!s && !present) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"missing private index row");
  dml_service_error cleanup={0};
  dml_service_code flush=dml_graph_flush(&p->graph,s?&cleanup:e);
  if (!s) s=flush;
  else if (flush) secondary(e,&s,cleanup.native_code,"closing index transaction failed");
  if (!s) { *out=entry_decode(wire); (*position)++; *found=true; dml_service_error_clear(e); }
  return s;
}
void dml_cas_pack_index_close(dml_cas_pack_index *p) {
  dml_service_code s=DML_SERVICE_OK; index_destroy(p,&s,NULL);
}

static dml_service_code validate_file(const char *path,const dml_cas_pack_info *expected,
    const char *parent,FILE *provided,dml_service_error *e) {
  if (common_alias(path,parent,expected,NULL,0,e)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!path || !*path || (parent && !*parent)) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"pack path required");
  dml_service_code s=descriptor(expected,true,e); FILE *f=provided; dml_cas_pack_index index={0};
  uint8_t *buffer=NULL,header[12],digest[32]; uint64_t size=0,position=12,edges=0,total_raw=0;
  uint32_t records=0,chunks=0; bool large=false;
  if (!s&&!f) { f=fopen(path,"rb"); if (!f) s=io(e,"opening pack failed"); }
  if (!s) s=file_size(f,&size,e);
  if (!s && size!=expected->size) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"whole pack size mismatch");
  if (!s) s=hash_span(f,0,size,digest,e);
  if (!s && memcmp(digest,expected->sha256,32)) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"whole pack SHA256 mismatch");
  if (!s) s=open_graph(&index.graph,parent,e);
  if (!s) s=load_index(f,expected->index_offset,expected,&index,e);
  if (!s) s=seek_to(f,0,e);
  if (!s) s=read_exact(f,header,12,e);
  if (!s && (memcmp(header,"DMLK",4) || dml_read_u32_le(header+8))) s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"invalid pack header magic/flags");
  if (!s && dml_read_u32_le(header+4)!=1) s=fail(e,DML_SERVICE_UNSUPPORTED_PROFILE,"unsupported pack version");
  size_t capacity=CHUNK_MAX;
  if (!s) { buffer=malloc(capacity); if (!buffer) s=fail(e,DML_SERVICE_RESOURCE_ERROR,"chunk allocation failed"); }
  while (!s && position<expected->index_offset) {
    if (expected->index_offset-position<12) { s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"truncated chunk header"); break; }
    s=read_exact(f,header,12,e); if (s) break;
    uint32_t stored=dml_read_u32_le(header),raw=dml_read_u32_le(header+4),codec=dml_read_u32_le(header+8);
    if (!raw || raw>FRAME_MAX || (codec==1 && raw>=LARGE_MIN+24) ||
        stored>expected->index_offset-position-12 || chunks>=expected->chunks) {
      s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"chunk bounds or count"); break;
    }
    if (raw>capacity) {
      void *next=realloc(buffer,raw); if (!next) { s=fail(e,DML_SERVICE_RESOURCE_ERROR,"singleton allocation failed"); break; }
      buffer=next; capacity=raw;
    }
    memory_sink sink={buffer,0,raw}; s=decode(f,stored,raw,codec,memory_write,&sink,e);
    uint32_t offset=0,in_chunk=0;
    while (!s && offset<raw) {
      if (raw-offset<24) { s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"partial frame in chunk"); break; }
      uint32_t packed=dml_read_u32_le(buffer+offset+4);
      if (packed<20 || packed>RECORD_MAX || packed>raw-offset-24 || records>=expected->records) {
        s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"frame bounds in chunk"); break;
      }
      uint32_t len=packed+24;
      if ((raw>CHUNK_MAX && (offset || len!=raw)) || (packed>=LARGE_MIN && (offset || len!=raw || codec))) {
        s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"singleton sizing policy"); break;
      }
      if (packed>=LARGE_MIN) large=true;
      s=frame_check(&index.graph,buffer+offset,len,position,offset,false,&edges,e);
      offset+=len; in_chunk++; records++;
    }
    if (!s && !in_chunk) s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"empty chunk");
    total_raw+=raw; position+=12+(uint64_t)stored; chunks++;
  }
  if (!s && (position!=expected->index_offset || records!=expected->records || chunks!=expected->chunks ||
      (large && (records!=1 || chunks!=1)) || (!large && total_raw>SMALL_MAX)))
    s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"body count or pack sizing mismatch");
  free(buffer); if(!provided)close_file(&f,&s,e); graph_close(&index.graph,&s,e);
  if (!s) dml_service_error_clear(e);
  return s;
}
dml_service_code dml_cas_pack_validate(const char *path,const dml_cas_pack_info *expected,
    const char *parent,dml_service_error *e) {
  return validate_file(path,expected,parent,NULL,e);
}

dml_service_code dml_cas_pack_complete_descriptor(const char *path,
    const dml_cas_pack_info *expected,dml_cas_pack_info *out,dml_service_error *e) {
  if (common_alias(path,NULL,expected,out,sizeof(*out),e)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!path || !*path || !out || !zero(out,sizeof(*out)))
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"pack path and zero descriptor required");
  dml_service_code s=descriptor(expected,false,e); FILE *f=NULL; uint64_t size=0;
  dml_cas_pack_info actual={0};dml_fs_metadata before={0};bool present=false;
  if (!s) s=checked_file_open(path,false,&f,&before,&present,e);
  if(s==DML_SERVICE_NOT_FOUND)s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"expected whole pack file is missing");
  if (!s) s=file_size(f,&size,e);
  if (!s && size!=expected->size) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"pack size differs from descriptor");
  if (!s) s=read_footer(f,size-32,expected,&actual,e);
  if (!s) s=checked_file_same(f,&before,e);
  close_file(&f,&s,e);
  if (!s) { *out=actual; dml_service_error_clear(e); }
  return s;
}
dml_service_code dml_cas_pack_extract(const char *path,
    const dml_cas_pack_info *expected,const dml_cas_pack_entry *entry,
    dml_buffer *out,dml_service_error *e) {
  if (common_alias(path,NULL,expected,out,sizeof(*out),e) ||
      overlap(entry,entry?sizeof(*entry):0,out,sizeof(*out)) ||
      overlap(entry,entry?sizeof(*entry):0,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!path || !*path || !entry || !out || out->data || out->len)
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"pack, entry and empty frame output required");
  dml_service_code s=descriptor(expected,true,e); FILE *f=NULL;
  uint8_t header[12],*chunk=NULL; dml_buffer result={0};
  if (!s && (entry->chunk_offset<12 || entry->chunk_offset>expected->index_offset-12 ||
      entry->frame_len<44 || entry->frame_len>FRAME_MAX))
    s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"extraction entry bounds");
  if (!s) { f=fopen(path,"rb"); if (!f) s=io(e,"opening verified pack failed"); }
  if (!s) s=seek_to(f,entry->chunk_offset,e);
  if (!s) s=read_exact(f,header,12,e);
  uint32_t stored=s?0:dml_read_u32_le(header),raw=s?0:dml_read_u32_le(header+4);
  if (!s && (!raw || raw>FRAME_MAX || stored>expected->index_offset-entry->chunk_offset-12 ||
      entry->offset_in_chunk>raw || entry->frame_len>raw-entry->offset_in_chunk))
    s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"extraction chunk bounds");
  if (!s) { chunk=malloc(raw); if (!chunk) s=fail(e,DML_SERVICE_RESOURCE_ERROR,"extraction chunk allocation failed"); }
  memory_sink sink={chunk,0,raw};
  if (!s) s=decode(f,stored,raw,dml_read_u32_le(header+8),memory_write,&sink,e);
  const uint8_t *frame=chunk?chunk+entry->offset_in_chunk:NULL;
  if (!s && (dml_read_u16_le(frame)!=entry->type || dml_read_u16_le(frame+2) ||
      dml_read_u32_le(frame+4)!=entry->frame_len-24 || memcmp(frame+8,entry->id.bytes,16)))
    s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"extracted frame differs from index");
  if (!s) {
    result.data=malloc(entry->frame_len);
    if (!result.data) s=fail(e,DML_SERVICE_RESOURCE_ERROR,"extracted frame allocation failed");
    else { memcpy(result.data,frame,entry->frame_len); result.len=entry->frame_len; }
  }
  free(chunk); close_file(&f,&s,e);
  if (s) dml_buffer_free(&result); else { *out=result; dml_service_error_clear(e); }
  return s;
}

typedef struct { dml_bytes frame; uint64_t position,start; } compare_sink;
static dml_service_code compare_write(void *context,const uint8_t *bytes,size_t n,dml_service_error *e) {
  compare_sink *sink=context; uint64_t end=sink->position+n;
  uint64_t first=sink->position>sink->start?sink->position:sink->start;
  uint64_t last=end<sink->start+sink->frame.len?end:sink->start+sink->frame.len;
  if (first<last && memcmp(bytes+(size_t)(first-sink->position),
      sink->frame.data+(size_t)(first-sink->start),(size_t)(last-first)))
    return fail(e,DML_SERVICE_INTEGRITY_ERROR,"same typed ID has conflicting native bytes across packs");
  sink->position=end; return DML_SERVICE_OK;
}
dml_service_code dml_cas_pack_compare(const char *path,
    const dml_cas_pack_info *expected,const dml_cas_pack_entry *entry,
    dml_bytes frame,dml_service_error *e) {
  if (!path || !entry || !frame.data || frame.len!=entry->frame_len)
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"comparison frame and exact entry required");
  dml_service_code s=descriptor(expected,true,e); FILE *f=NULL; uint8_t h[12];
  if (!s && (entry->chunk_offset<12 || entry->chunk_offset>expected->index_offset-12))
    s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"comparison chunk offset");
  if (!s) { f=fopen(path,"rb"); if (!f) s=io(e,"opening comparison pack failed"); }
  if (!s) s=seek_to(f,entry->chunk_offset,e);
  if (!s) s=read_exact(f,h,12,e);
  uint32_t stored=s?0:dml_read_u32_le(h),raw=s?0:dml_read_u32_le(h+4);
  if (!s && (!raw || raw>FRAME_MAX || stored>expected->index_offset-entry->chunk_offset-12 ||
      entry->offset_in_chunk>raw || frame.len>raw-entry->offset_in_chunk))
    s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"comparison frame bounds");
  compare_sink sink={frame,0,entry->offset_in_chunk};
  if (!s) s=decode(f,stored,raw,dml_read_u32_le(h+8),compare_write,&sink,e);
  close_file(&f,&s,e); return s;
}

/* Chunks use a bounded output buffer. A large singleton bypasses compression. */
static dml_service_code write_chunk(FILE *out,const uint8_t *raw,uint32_t n,uint64_t *position,dml_service_error *e) {
  uint8_t *compressed=NULL; uint32_t stored=n,codec=0; dml_service_code s=DML_SERVICE_OK;
  if (n<LARGE_MIN+24) {
    compressed=malloc(n);
    if (!compressed) return fail(e,DML_SERVICE_RESOURCE_ERROR,"compressed chunk allocation failed");
    codec_heap heap={0}; mz_stream z={0}; z.zalloc=codec_alloc; z.zfree=codec_free; z.opaque=&heap;
    int result=mz_deflateInit(&z,6);
    if (result!=MZ_OK) s=fail(e,DML_SERVICE_RESOURCE_ERROR,"chunk compressor allocation failed");
    else {
      z.next_in=raw; z.avail_in=n; z.next_out=compressed; z.avail_out=n;
      result=mz_deflate(&z,MZ_FINISH);
      if (result==MZ_STREAM_END && z.total_out<n) { stored=(uint32_t)z.total_out; codec=1; }
      else if (result!=MZ_OK && result!=MZ_BUF_ERROR && result!=MZ_STREAM_END) s=fail(e,DML_SERVICE_RESOURCE_ERROR,"chunk compressor failed");
      mz_deflateEnd(&z);
    }
  }
  uint8_t h[12]; dml_write_u32_le(h,stored); dml_write_u32_le(h+4,n); dml_write_u32_le(h+8,codec);
  if (!s) s=write_exact(out,h,12,e);
  if (!s) s=write_exact(out,codec?compressed:raw,stored,e);
  if (!s) *position+=12+(uint64_t)stored;
  free(compressed); return s;
}
static dml_service_code dump_index(dml_commit_graph *g,FILE *f,uint32_t records,dml_service_error *e) {
  uint8_t key[18]; size_t len=0; pack_row row; bool found=false; uint32_t n=0;
  dml_service_code s=DML_SERVICE_OK;
  while (!s) {
    s=dml_graph_scan(g,'i',key,&len,sizeof(key),&row,sizeof(row),&found,e);
    if (s || !found) break;
    s=write_exact(f,row.wire,36,e); n++;
  }
  if (!s && n!=records) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"private record count mismatch");
  return s;
}
dml_service_code dml_cas_pack_build(const char *frames_path,const char *path,
    const char *parent,dml_cas_pack_info *out,dml_service_error *e) {
  if (common_alias(path,parent,NULL,out,sizeof(*out),e) || path_alias(frames_path,out,sizeof(*out)) ||
      path_alias(frames_path,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!frames_path || !*frames_path || !path || !*path || !strcmp(frames_path,path) ||
      !out || !zero(out,sizeof(*out)) || (parent && !*parent))
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"input, fresh pack path and zero output required");
  dml_service_code s=DML_SERVICE_OK; FILE *input=NULL,*output=NULL,*rawfile=NULL,*zipfile=NULL;
  dml_commit_graph graph={0}; char *rawpath=NULL,*zippath=NULL; bool owned=false,rawowned=false,zipowned=false;
  uint8_t *frame=NULL,*chunk=NULL; uint32_t chunk_len=0,chunk_records=0; uint64_t position=12,total=0,edges=0;
  dml_cas_pack_info info={0}; uint8_t header[32]; uint64_t count=0,size=0;
  input=fopen(frames_path,"rb"); if (!input) s=io(e,"opening DMLF source failed");
  if (!s) s=file_size(input,&size,e);
  if (!s && (size<16 || size>SMALL_MAX+16+24+RECORD_MAX)) s=fail(e,DML_SERVICE_INVALID_BOUNDS,"DMLF input size outside one-pack bounds");
  if (!s) s=read_exact(input,header,16,e);
  if (!s && memcmp(header,"DMLF",4)) s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"wrong DMLF magic");
  if (!s && dml_read_u32_le(header+4)!=1) s=fail(e,DML_SERVICE_UNSUPPORTED_PROFILE,"unsupported DMLF version");
  if (!s) {
    count=dml_read_u64_le(header+8);
    if (!count || count>COUNT_MAX || count>INDEX_MAX/36 || count>(size-16)/44)
      s=fail(e,DML_SERVICE_INVALID_BOUNDS,"empty or oversized DMLF record count");
  }
  if (!s) s=open_graph(&graph,parent,e);
  if (!s) {
    frame=malloc(FRAME_MAX); chunk=malloc(CHUNK_MAX);
    if (!frame || !chunk) s=fail(e,DML_SERVICE_RESOURCE_ERROR,"frame/chunk allocation failed");
  }
  if (!s) { output=fopen(path,"wbx"); if (!output) s=io(e,"creating exclusive pack output failed"); else owned=true; }
  if (!s) { memcpy(header,"DMLK",4); dml_write_u32_le(header+4,1); dml_write_u32_le(header+8,0); s=write_exact(output,header,12,e); }
  for (uint64_t i=0; !s && i<count; i++) {
    s=read_exact(input,frame,24,e); if (s) break;
    uint32_t packed=dml_read_u32_le(frame+4);
    if (packed<20 || packed>RECORD_MAX) { s=fail(e,DML_SERVICE_INVALID_BOUNDS,"packed record length bounds"); break; }
    uint32_t len=packed+24;
    if ((packed>=LARGE_MIN && count!=1) || (count>1 && total>SMALL_MAX-len) ||
        (packed<LARGE_MIN && total+len>SMALL_MAX)) {
      s=fail(e,DML_SERVICE_INVALID_BOUNDS,"input does not fit one sizing-policy pack"); break;
    }
    s=read_exact(input,frame+24,packed,e); if (s) break;
    if (chunk_len && len>CHUNK_MAX-chunk_len) {
      s=write_chunk(output,chunk,chunk_len,&position,e); if (s) break;
      info.chunks++; chunk_len=0; chunk_records=0;
    }
    s=frame_check(&graph,frame,len,position,chunk_len,true,&edges,e); if (s) break;
    if (len>CHUNK_MAX) {
      s=write_chunk(output,frame,len,&position,e); info.chunks++;
    } else { memcpy(chunk+chunk_len,frame,len); chunk_len+=len; chunk_records++; }
    total+=len; info.records++;
  }
  (void)chunk_records;
  if (!s && chunk_len) { s=write_chunk(output,chunk,chunk_len,&position,e); info.chunks++; }
  if (!s) {
    int extra=fgetc(input);
    if (extra!=EOF) s=fail(e,DML_SERVICE_PROTOCOL_ERROR,"trailing DMLF bytes");
    else if (ferror(input)) s=io(e,"reading DMLF EOF failed");
  }
  close_file(&input,&s,e);
  if (!s) {
    info.index_offset=position; rawpath=join(graph.directory,"raw-index"); zippath=join(graph.directory,"zlib-index");
    if (!rawpath || !zippath) s=fail(e,DML_SERVICE_RESOURCE_ERROR,"index spool path allocation failed");
  }
  if (!s) { rawfile=fopen(rawpath,"wb+x"); if (!rawfile) s=io(e,"creating raw index spool failed"); else rawowned=true; }
  if (!s) { zipfile=fopen(zippath,"wb+x"); if (!zipfile) s=io(e,"creating compressed index spool failed"); else zipowned=true; }
  uint64_t rawlen=(uint64_t)info.records*36,stored=0;
  if (!s) s=dump_index(&graph,rawfile,info.records,e);
  if (!s) s=compress_file(rawfile,zipfile,rawlen,&stored,e);
  bool compressed=stored<rawlen;
  if (!s) {
    uint64_t payload=compressed?stored:rawlen;
    if (payload+44>TAIL_MAX || position+payload+44>PACK_MAX) s=fail(e,DML_SERVICE_INVALID_BOUNDS,"pack/index size limit");
    else {
      dml_write_u32_le(header,compressed?1:0); dml_write_u32_le(header+4,(uint32_t)payload); dml_write_u32_le(header+8,info.records);
      s=write_exact(output,header,12,e);
      FILE *chosen=compressed?zipfile:rawfile;
      if (!s) s=seek_to(chosen,0,e);
      if (!s) s=copy_span(chosen,output,payload,e);
      if (!s) {
        info.size=position+12+payload+32;
        memcpy(header,"DMLK",4); dml_write_u32_le(header+4,1); dml_write_u64_le(header+8,info.index_offset);
        dml_write_u64_le(header+16,info.size-info.index_offset); dml_write_u32_le(header+24,info.records); dml_write_u32_le(header+28,info.chunks);
        s=write_exact(output,header,32,e);
      }
    }
  }
  close_file(&rawfile,&s,e); close_file(&zipfile,&s,e);
  if (!s) s=sync_file(output,e);
  close_file(&output,&s,e);
  if (!s) { output=fopen(path,"rb"); if (!output) s=io(e,"opening finished pack for hashing failed"); }
  if (!s) s=hash_span(output,0,info.size,info.sha256,e);
  if (!s) s=hash_span(output,info.index_offset,info.size-info.index_offset,info.index_sha256,e);
  close_file(&output,&s,e);
  if (rawowned) remove_owned(rawpath,&s,e);
  if (zipowned) remove_owned(zippath,&s,e);
  graph_close(&graph,&s,e);
  if (!s) s=sync_parent(path,e);
  if (s && owned) remove_owned(path,&s,e);
  free(rawpath); free(zippath); free(frame); free(chunk);
  if (!s) { *out=info; dml_service_error_clear(e); }
  return s;
}

dml_service_code dml_cas_pack_install(const char *source,const char *destination,
    const dml_cas_pack_info *expected,const char *parent,dml_service_error *e) {
  if (!source||!*source||!destination||!*destination||!strcmp(source,destination))
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"distinct pack install paths required");
  dml_service_code s=descriptor(expected,true,e); FILE *in=NULL,*out=NULL,*existing=NULL;
  dml_fs_metadata before={0};bool present=false;
  if (!s) s=checked_file_open(destination,true,&existing,&before,&present,e);
  if (!s&&present) {
    s=validate_file(destination,expected,parent,existing,e);
    if(!s)s=checked_file_same(existing,&before,e);
    close_file(&existing,&s,e);return s;
  }
  char *temporary=NULL; bool owned=false; uint8_t nonce[32];
  if (!s) {
    size_t n=strlen(destination); temporary=malloc(n+70);
    if (!temporary) s=fail(e,DML_SERVICE_RESOURCE_ERROR,"pack install path allocation failed");
    else {
      static const char hex[]="0123456789abcdef";
      memcpy(temporary,destination,n); memcpy(temporary+n,".tmp.",5);
      dml_sha256((const uint8_t *)source,strlen(source),nonce);
      for (size_t i=0;i<32;i++) { temporary[n+5+i*2]=hex[nonce[i]>>4]; temporary[n+6+i*2]=hex[nonce[i]&15]; }
      temporary[n+69]=0;
    }
  }
  if (!s) s=checked_file_open(source,false,&in,&before,&present,e);
  uint64_t size=0;
  if (!s) s=file_size(in,&size,e);
  if (!s&&size!=expected->size) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"pack install source size changed");
  if (!s) s=seek_to(in,0,e);
  if (!s) { out=fopen(temporary,"wb+x"); if (!out) s=io(e,"creating exclusive pack install temporary failed"); else owned=true; }
  if (!s) s=copy_span(in,out,expected->size,e);
  if (!s) s=checked_file_same(in,&before,e);
  if (!s) s=sync_file(out,e);
  if (!s) s=hash_span(out,0,expected->size,nonce,e);
  if (!s&&memcmp(nonce,expected->sha256,32)) s=fail(e,DML_SERVICE_INTEGRITY_ERROR,"copied pack SHA256 mismatch");
  close_file(&in,&s,e); close_file(&out,&s,e);
  if (!s) {
    if (pack_install_noreplace(temporary,destination)) s=io(e,"atomic no-replace pack install failed");
    else {
#ifdef _WIN32
      owned=false;
#else
      remove_owned(temporary,&s,e); if (!s) owned=false;
#endif
    }
    if (!s) s=sync_parent(destination,e);
  }
  if (owned) remove_owned(temporary,&s,e);
  free(temporary);
  if (!s) dml_service_error_clear(e);
  return s;
}

static char *cache_directory(const char *repository,const char *override) {
  if (override) {
    char *p=malloc(strlen(override)+1); if (p) strcpy(p,override); return p;
  }
  return repository?join(repository,".dml-pack-cache"):NULL;
}
static char *cache_path(const char *directory,const dml_cas_pack_info *p) {
  static const char hex[]="0123456789abcdef"; char name[69];
  for (size_t i=0;i<32;i++) { name[2*i]=hex[p->sha256[i]>>4]; name[2*i+1]=hex[p->sha256[i]&15]; }
  memcpy(name+64,".idx",5); return join(directory,name);
}
static bool cache_alias(const char *repository,const char *override,const char *tail,
    const char *parent,const dml_cas_pack_info *expected,void *out,size_t n,bool *found,dml_service_error *e) {
  return common_alias(tail,parent,expected,out,n,e) || overlap(found,sizeof(*found),out,n) ||
      overlap(found,sizeof(*found),e,sizeof(*e)) || overlap(found,sizeof(*found),expected,expected?sizeof(*expected):0) ||
      path_alias(repository,out,n) || path_alias(repository,found,sizeof(*found)) || path_alias(repository,e,sizeof(*e)) ||
      path_alias(override,out,n) || path_alias(override,found,sizeof(*found)) || path_alias(override,e,sizeof(*e)) ||
      path_alias(tail,found,sizeof(*found)) || path_alias(parent,found,sizeof(*found)) ||
      path_alias(repository,expected,expected?sizeof(*expected):0) || path_alias(override,expected,expected?sizeof(*expected):0);
}
dml_service_code dml_cas_pack_cache_open(const char *repository,const char *override,
    const dml_cas_pack_info *expected,const char *parent,dml_cas_pack_index **out,
    bool *found,dml_service_error *e) {
  if (cache_alias(repository,override,NULL,parent,expected,out,sizeof(*out),found,e)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!out || *out || !found || (repository && !*repository) || (override && !*override) || (parent && !*parent))
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"cache operands required");
  dml_service_code s=descriptor(expected,false,e); if (s) return s;
  if (!repository && !override) { *found=false; dml_service_error_clear(e); return DML_SERVICE_OK; }
  char *directory=cache_directory(repository,override),*path=NULL;
  if (directory) path=cache_path(directory,expected);
  if (!directory || !path) s=fail(e,DML_SERVICE_RESOURCE_ERROR,"cache path allocation failed");
  struct stat st;
  if (!s && stat(path,&st)) {
    if (errno==ENOENT) { *found=false; dml_service_error_clear(e); }
    else s=io(e,"inspecting cache failed");
  } else if (!s) {
    s=dml_cas_pack_index_open(path,expected,parent,out,e);
    if (s==DML_SERVICE_INTEGRITY_ERROR || s==DML_SERVICE_PROTOCOL_ERROR || s==DML_SERVICE_UNSUPPORTED_PROFILE || s==DML_SERVICE_INVALID_BOUNDS) {
      s=DML_SERVICE_OK; *found=false; dml_service_error_clear(e);
    } else if (!s) *found=true;
  }
  free(directory); free(path); return s;
}
dml_service_code dml_cas_pack_cache_store(const char *repository,const char *override,
    const char *tail,const dml_cas_pack_info *expected,const char *parent,dml_service_error *e) {
  if (cache_alias(repository,override,tail,parent,expected,NULL,0,NULL,e)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!tail || !*tail || (repository && !*repository) || (override && !*override) || (parent && !*parent))
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"cache paths required");
  dml_cas_pack_index *index=NULL; dml_service_code s=dml_cas_pack_index_open(tail,expected,parent,&index,e);
  if (s) return s;
  char *directory=NULL,*path=NULL,*temporary=NULL; FILE *in=NULL,*out=NULL; bool owned=false;
  if (repository || override) {
    directory=cache_directory(repository,override);
    if (directory) path=cache_path(directory,expected);
    const char *base=strrchr(index->graph.directory,'/');
#ifdef _WIN32
    const char *back=strrchr(index->graph.directory,'\\'); if (back && (!base || back>base)) base=back;
#endif
    if (directory) temporary=join(directory,base?base+1:index->graph.directory);
    if (!directory || !path || !temporary) s=fail(e,DML_SERVICE_RESOURCE_ERROR,"cache install path allocation failed");
    if (!s) {
#ifdef _WIN32
      int n=_mkdir(directory);
#else
      int n=mkdir(directory,0700);
#endif
      if (n && errno!=EEXIST) s=io(e,"creating cache directory failed");
    }
    if (!s) { in=fopen(tail,"rb"); if (!in) s=io(e,"opening verified cache source failed"); }
    if (!s) { out=fopen(temporary,"wbx"); if (!out) s=io(e,"creating exclusive cache temporary failed"); else owned=true; }
    if (!s) s=copy_span(in,out,expected->size-expected->index_offset,e);
    if (!s) s=sync_file(out,e);
    close_file(&in,&s,e); close_file(&out,&s,e);
    /* Verify the copied bytes too: never publish a source changed after its
     * first verification. The cache reader validates again on every hit. */
    dml_cas_pack_index *copied=NULL;
    if (!s) s=dml_cas_pack_index_open(temporary,expected,parent,&copied,e);
    index_destroy(copied,&s,e);
    /* Replacement is the last fallible operation: a reported failure must not
     * alter an existing cache. Unlike authoritative pack publication, this
     * recoverable cache promises atomic replacement, not durable parent rename.
     * Complete verification, scratch cleanup and temporary durability first. */
    index_destroy(index,&s,e); index=NULL;
    if (!s) s=sync_parent(temporary,e);
    if (!s) {
#ifdef _WIN32
      if (!MoveFileExA(temporary,path,MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { errno=EIO; s=io(e,"atomic cache replacement failed"); }
#else
      if (rename(temporary,path)) s=io(e,"atomic cache replacement failed");
#endif
      if (!s) owned=false;
    }
  }
  if (owned) remove_owned(temporary,&s,e);
  free(directory); free(path); free(temporary); index_destroy(index,&s,e);
  if (!s) dml_service_error_clear(e);
  return s;
}
