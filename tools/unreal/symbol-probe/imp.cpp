// Read-only symbol probe. sym <dll> <mask> [...]: every function matching the mask, through dbghelp and DIA.
#include <windows.h>
#include <dbghelp.h>
#include <dia2.h>
#include <cvconst.h>
#include <diacreate.h>
#include <atlbase.h>
#include <stdio.h>
#include <chrono>
#include <string>
#include <vector>
#include <map>
using C=std::chrono::steady_clock;
static double ms(C::time_point a){ return std::chrono::duration<double,std::milli>(C::now()-a).count(); }
static HANDLE P=(HANDLE)0x1234; static DWORD64 base;
static DWORD ti(ULONG t,IMAGEHLP_SYMBOL_TYPE_INFO k,bool*ok=0){ DWORD v=0; BOOL b=SymGetTypeInfo(P,base,t,k,&v); if(ok)*ok=b; return b?v:~0u; }
static std::wstring tn(IDiaSymbol*t){ if(!t) return L"?"; DWORD tag=0; t->get_symTag(&tag); CComBSTR n; t->get_name(&n); ULONGLONG len=0; t->get_length(&len); BOOL c=0; t->get_constType(&c); std::wstring s=c?L"const ":L"";
 if(tag==SymTagPointerType){ CComPtr<IDiaSymbol> p; t->get_type(&p); BOOL r=0; t->get_reference(&r); return tn(p)+(r?L"&":L"*"); }
 if(tag==SymTagBaseType){ DWORD b; t->get_baseType(&b); return s+L"base"+std::to_wstring(b)+L"/"+std::to_wstring(len); }
 return s+(tag==SymTagEnum?L"enum ":tag==SymTagUDT?L"udt ":L"tag"+std::to_wstring(tag)+L" ")+(n?std::wstring(n):L"")+L"/"+std::to_wstring(len); }
static int g_n; static std::map<DWORD64,int> g_addr;
static BOOL CALLBACK en(PSYMBOL_INFO s,ULONG,PVOID){ if(s->Tag!=SymTagFunction&&s->Tag!=SymTagPublicSymbol) return TRUE; g_n++; if(g_n<=6) printf("  dh tag %lu rva %llx type %lu index %lu flags %lx %s\n",s->Tag,s->Address-base,s->TypeIndex,s->Index,s->Flags,s->Name); 
  if(s->Tag==SymTagFunction&&g_n<=3){ DWORD t=s->TypeIndex; printf("     symtag %lu ret %lu cc %lu count %lu thisadjust %lu classparent %lu offset %lu objptr %lu vbase %lu\n",ti(t,TI_GET_SYMTAG),ti(t,TI_GET_TYPEID),ti(t,TI_GET_CALLING_CONVENTION),ti(t,TI_GET_COUNT),ti(t,TI_GET_THISADJUST),ti(t,TI_GET_CLASSPARENTID),ti(t,TI_GET_OFFSET),ti(t,TI_GET_OBJECTPOINTERTYPE),ti(s->Index,TI_GET_VIRTUALBASEOFFSET)); } return TRUE; }

static CComPtr<IDiaSymbol> udt(IDiaSymbol*gl,const wchar_t*n){ CComPtr<IDiaEnumSymbols> e; gl->findChildrenEx(SymTagUDT,n,nsfCaseSensitive,&e); CComPtr<IDiaSymbol> s,best; ULONG g; ULONGLONG bl=0; while(e&&SUCCEEDED(e->Next(1,&s,&g))&&g){ ULONGLONG l=0; s->get_length(&l); if(!best||l>bl){best=s;bl=l;} s.Release(); } return best; }
static void members(IDiaSymbol*c,const wchar_t*m,LONG off,int depth){ CComPtr<IDiaEnumSymbols> e; CComPtr<IDiaSymbol> s; ULONG g; c->findChildrenEx(SymTagFunction,m,nsfCaseSensitive,&e);
 while(e&&SUCCEEDED(e->Next(1,&s,&g))&&g){ BOOL v=0,in=0,cp=0,st=0; DWORD vo=0,rva=0,loc=0; s->get_virtual(&v); s->get_intro(&in); s->get_pure(&cp); s->get_isStatic(&st); s->get_virtualBaseOffset(&vo); s->get_relativeVirtualAddress(&rva); s->get_locationType(&loc); CComPtr<IDiaSymbol> ft,rt,ot; s->get_type(&ft); if(ft){ft->get_type(&rt); ft->get_objectPointerType(&ot);} DWORD n=0; if(ft) ft->get_count(&n); printf("  %*s%ls::%ls virt %d intro %d voff %lu pure %d loc %lu rva %lx argcount %lu ret=%ls this=%ls subobject +%ld\n",depth*2,"",tn(c).c_str(),m,v,in,vo,cp,loc,rva,n,tn(rt).c_str(),ot?tn(ot).c_str():L"-",off); s.Release(); }
 e.Release(); c->findChildren(SymTagBaseClass,0,nsNone,&e); while(e&&SUCCEEDED(e->Next(1,&s,&g))&&g){ LONG o=0; BOOL vb=0; s->get_offset(&o); s->get_virtualBaseClass(&vb); CComPtr<IDiaSymbol> t; s->get_type(&t); if(vb) printf("  virtual base!\n"); if(t) members(t,m,off+o,depth+1); s.Release(); } }

int wmain(int ac,wchar_t**av){ setvbuf(stdout,0,_IONBF,0); CoInitialize(0); std::vector<std::wstring> mods; FILE*f=_wfopen(av[1],L"rt,ccs=UTF-8"); wchar_t l[1000]; while(fgetws(l,1000,f)){ std::wstring w=l; while(!w.empty()&&(w.back()==L'\n'||w.back()==L'\r')) w.pop_back(); mods.push_back(w);} 
 auto T=C::now(); int ok=0; double worst=0; std::vector<CComPtr<IDiaSymbol>> gs; std::vector<CComPtr<IDiaSession>> ss; std::vector<std::wstring> nm;
 for(auto&m:mods){ auto t=C::now(); CComPtr<IDiaDataSource> ds; NoRegCoCreate(L"C:\\Program Files\\Microsoft Visual Studio\\18\\Community\\DIA SDK\\bin\\amd64\\msdia140.dll",CLSID_DiaSource,IID_IDiaDataSource,(void**)&ds); if(ds->loadDataForExe(m.c_str(),0,0)) continue; CComPtr<IDiaSession> se; ds->openSession(&se); CComPtr<IDiaSymbol> g; se->get_globalScope(&g); gs.push_back(g); ss.push_back(se); nm.push_back(m.substr(m.rfind(L'\\')+1)); ok++; if(ms(t)>worst) worst=ms(t); }
 printf("%zu modules, %d with symbols, open %.0f ms, worst %.0f ms\n",mods.size(),ok,ms(T),worst);
 for(int r=0;r<2;r++) for(int i=2;i<ac;i++){ auto t=C::now(); std::wstring hit; int n=0; for(size_t k=0;k<gs.size();k++){ CComPtr<IDiaEnumSymbols> e; gs[k]->findChildrenEx(SymTagFunction,av[i],nsfCaseSensitive,&e); LONG c=0; if(e) e->get_Count(&c); if(c){ n++; if(n<4) hit+=nm[k]+L" "; } } printf("  %ls: in %d modules (%ls) %.1f ms\n",av[i],n,hit.c_str(),ms(t)); }
}
