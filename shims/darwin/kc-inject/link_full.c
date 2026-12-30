#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "linker.h"
static uint8_t *readf(const char *p, size_t *n){FILE*f=fopen(p,"rb");if(!f){perror(p);exit(1);}fseek(f,0,SEEK_END);long s=ftell(f);rewind(f);uint8_t*b=malloc(s);if(fread(b,1,s,f)!=(size_t)s)exit(1);fclose(f);*n=s;return b;}
static void st_add(SymTable *st, const char *name, uint64_t addr){
  if(st->count>=st->cap){ st->cap=st->cap?st->cap*2:1024; st->syms=realloc(st->syms, st->cap*sizeof(Sym)); }
  st->syms[st->count].name=strdup(name); st->syms[st->count].addr=addr; st->count++;
}
static int cmp_sym(const void*a,const void*b){ const Sym*x=a,*y=b; int r=strcmp(x->name,y->name); if(r)return r; return (x->addr<y->addr)?-1:(x->addr>y->addr); }
int main(int argc,char**argv){
  // argv[1]=kernel, argv[2]=kext binary, argv[3]=load vmaddr (hex), argv[4]=output
  size_t ks; uint8_t *kd=readf(argv[1],&ks);
  SymTable st={0}; if(symtab_build_from_macho(&st,kd,ks)!=0){fprintf(stderr,"kernel symtab failed\n");return 1;}
  fprintf(stderr,"kernel syms: %zu\n",st.count);
  // walk fileset entries
  uint32_t ncmds=*(uint32_t*)(kd+16); size_t off=32;
  int added=0, nk=0;
  for(uint32_t i=0;i<ncmds;i++){
    uint32_t cmd=*(uint32_t*)(kd+off), sz=*(uint32_t*)(kd+off+4);
    if(cmd==0x80000035 && sz>=32){
      uint64_t vmaddr=*(uint64_t*)(kd+off+8), fileoff=*(uint64_t*)(kd+off+16);
      uint32_t idoff=*(uint32_t*)(kd+off+24);
      const char *id=(const char*)(kd+off+idoff);
      if(fileoff==0){ off+=sz; continue; } // kernel itself
      // embedded macho at kd+fileoff
      uint8_t *k=kd+fileoff;
      if(*(uint32_t*)k!=0xfeedfacf){ off+=sz; continue; }
      uint32_t kncmds=*(uint32_t*)(k+16); size_t kp=32; int got=0;
      for(uint32_t j=0;j<kncmds;j++){
        uint32_t kc=*(uint32_t*)(k+kp), ksz=*(uint32_t*)(k+kp+4);
        if(kc==2 && ksz>=24){
          uint32_t symoff=*(uint32_t*)(k+kp+8), nsyms=*(uint32_t*)(k+kp+12);
          uint32_t stroff=*(uint32_t*)(k+kp+16), strsize=*(uint32_t*)(k+kp+20);
          const uint8_t *nl=k+symoff; const char *strtab=(const char*)(k+stroff);
          for(uint32_t s=0;s<nsyms;s++){
            uint8_t n_type=nl[s*16+4]; uint16_t n_desc=*(uint16_t*)(nl+s*16+6); uint64_t n_value=*(uint64_t*)(nl+s*16+8); uint32_t n_strx=*(uint32_t*)(nl+s*16);
            (void)n_desc;
            if(n_type & 0xE0) continue; // N_STAB
            if((n_type & 0x0E)==0x0E && n_value && (n_type & 0x01)){ // N_SECT | N_EXT
              if(n_strx<strsize) st_add(&st, strtab+n_strx, n_value);
            }
          }
          got=1; break;
        }
        kp+=ksz;
      }
      if(got) nk++;
      if(nk<=3) fprintf(stderr,"  fileset %s fileoff=%llx vmaddr=%llx got=%d\n",id,(unsigned long long)fileoff,(unsigned long long)vmaddr,got);
    }
    off+=sz;
  }
  // Also scan kexts embedded in __PRELINK_TEXT without LC_FILESET_ENTRY (e.g. IOAudioFamily):
  // find __PRELINK_INFO, scan for _PrelinkExecutableFileOffset integer values and parse Mach-O symtabs.
  {
    size_t o2=32;
    for(uint32_t i=0;i<ncmds;i++){
      uint32_t cmd=*(uint32_t*)(kd+o2), sz=*(uint32_t*)(kd+o2+4);
      if(cmd==0x19 && !memcmp(kd+o2+8,"__PRELINK_INFO",14)){
        uint64_t fo=*(uint64_t*)(kd+o2+40), fs=*(uint64_t*)(kd+o2+48);
        const char *pl=(const char*)(kd+fo);
        const char *pat="<key>_PrelinkExecutableFileOffset</key>";
        const char *q=pl, *end=pl+fs;
        int extra=0;
        while((q=memmem(q, end-q, pat, strlen(pat)))!=NULL){
          const char *gt=memchr(q,'>',end-q);
          if(!gt){q+=strlen(pat);continue;}
          const char *gt2=memchr(gt+1,'>',end-gt-1);
          if(!gt2){q=gt+1;continue;}
          uint64_t off=strtoull(gt2+1,NULL,0);
          q=gt2+1;
          if(off==0 || off+32>ks) continue;
          uint8_t *k=kd+off;
          if(*(uint32_t*)k!=0xfeedfacf) continue;
          uint32_t kncmds=*(uint32_t*)(k+16); size_t kp=32;
          for(uint32_t j=0;j<kncmds;j++){
            uint32_t kc=*(uint32_t*)(k+kp), ksz=*(uint32_t*)(k+kp+4);
            if(kc==2 && ksz>=24){
              uint32_t symoff=*(uint32_t*)(k+kp+8), nsyms=*(uint32_t*)(k+kp+12);
              uint32_t stroff=*(uint32_t*)(k+kp+16), strsize=*(uint32_t*)(k+kp+20);
              const uint8_t *nl=k+symoff; const char *strtab=(const char*)(k+stroff);
              for(uint32_t s=0;s<nsyms;s++){
                uint8_t n_type=nl[s*16+4]; uint64_t n_value=*(uint64_t*)(nl+s*16+8); uint32_t n_strx=*(uint32_t*)(nl+s*16);
                if(n_type & 0xE0) continue;
                if((n_type & 0x0E)==0x0E && n_value && (n_type & 0x01) && n_strx<strsize)
                  st_add(&st, strtab+n_strx, n_value);
              }
              extra++; break;
            }
            kp+=ksz;
          }
        }
        fprintf(stderr,"extra kexts from __PRELINK_INFO: %d\n", extra);
        break;
      }
      o2+=sz;
    }
  }
  for(int a=5;a<argc;a++){
    uint64_t off=strtoull(argv[a],NULL,0);
    if(off+32>ks) continue;
    uint8_t *k=kd+off;
    if(*(uint32_t*)k!=0xfeedfacf) continue;
    uint32_t kncmds=*(uint32_t*)(k+16); size_t kp=32;
    for(uint32_t j=0;j<kncmds;j++){
      uint32_t kc=*(uint32_t*)(k+kp), ksz=*(uint32_t*)(k+kp+4);
      if(kc==2 && ksz>=24){
        uint32_t symoff=*(uint32_t*)(k+kp+8), nsyms=*(uint32_t*)(k+kp+12);
        uint32_t stroff=*(uint32_t*)(k+kp+16), strsize=*(uint32_t*)(k+kp+20);
        const uint8_t *nl=k+symoff; const char *strtab=(const char*)(k+stroff);
        for(uint32_t s=0;s<nsyms;s++){
          uint8_t n_type=nl[s*16+4]; uint64_t n_value=*(uint64_t*)(nl+s*16+8); uint32_t n_strx=*(uint32_t*)(nl+s*16);
          if(n_type & 0xE0) continue;
          if((n_type & 0x0E)==0x0E && n_value && (n_type & 0x01) && n_strx<strsize)
            st_add(&st, strtab+n_strx, n_value);
        }
        break;
      }
      kp+=ksz;
    }
  }
  qsort(st.syms, st.count, sizeof(Sym), cmp_sym);
  fprintf(stderr,"total syms after fileset merge: %zu (from %d kexts)\n", st.count, nk);
  size_t es; uint8_t *ed=readf(argv[2],&es);
  uint64_t base=strtoull(argv[3],NULL,16);
  LinkedKext lk; memset(&lk,0,sizeof lk);
  if(link_kext(ed,es,&st,base,&lk)!=0){fprintf(stderr,"link_kext failed\n");return 1;}
  patch_kmod_info(&lk);
  fprintf(stderr,"linked: size=%zu extent=%llx kmod=%llx\n",lk.linked_size,(unsigned long long)lk.vm_extent,(unsigned long long)lk.kmod_info_addr);
  FILE*o=fopen(argv[4],"wb"); fwrite(lk.linked_data,1,lk.linked_size,o); fclose(o);
  return 0;
}
