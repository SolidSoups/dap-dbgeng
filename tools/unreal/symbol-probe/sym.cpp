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
int wmain(int ac,wchar_t**av){ setvbuf(stdout,0,_IONBF,0);
 SymSetOptions(SYMOPT_UNDNAME|SYMOPT_DEFERRED_LOADS|SYMOPT_LOAD_LINES); SymInitialize(P,0,FALSE); auto t=C::now();
 base=SymLoadModuleExW(P,0,av[1],0,0x180000000ull,0,0,0); IMAGEHLP_MODULEW64 mi{sizeof mi}; SymGetModuleInfoW64(P,base,&mi); printf("dbghelp load %.1f ms type %d\n",ms(t),mi.SymType);
 CoInitialize(0); CComPtr<IDiaDataSource> ds; HRESULT hr=NoRegCoCreate(L"C:\\Program Files\\Microsoft Visual Studio\\18\\Community\\DIA SDK\\bin\\amd64\\msdia140.dll",CLSID_DiaSource,IID_IDiaDataSource,(void**)&ds); t=C::now();
 std::wstring pdb=av[1]; pdb=pdb.substr(0,pdb.size()-3)+L"pdb"; hr=ds->loadDataFromPdb(pdb.c_str()); CComPtr<IDiaSession> se; ds->openSession(&se); se->put_loadAddress(base); CComPtr<IDiaSymbol> gl; se->get_globalScope(&gl); printf("dia load %lx %.1f ms\n",hr,ms(t));
 for(int i=2;i<ac;i++){ std::wstring m=av[i]; printf("== %ls\n",m.c_str()); char nm[2000]; sprintf(nm,"%ls",m.c_str()); g_n=0; t=C::now(); SymEnumSymbols(P,base,nm,en,0); printf("  dbghelp: %d functions, %.1f ms\n",g_n,ms(t));
  t=C::now(); CComPtr<IDiaEnumSymbols> e; gl->findChildrenEx(SymTagFunction,m.c_str(),nsfRegularExpression|nsfCaseSensitive,&e); LONG n=0; if(e) e->get_Count(&n); printf("  dia: %ld functions, %.1f ms\n",n,ms(t));
  ULONG got; int k=0; CComPtr<IDiaSymbol> f; while(e&&SUCCEEDED(e->Next(1,&f,&got))&&got==1&&k++<8){ CComBSTR na,und; f->get_name(&na); DWORD rva=0; f->get_relativeVirtualAddress(&rva); BOOL virt=0,intro=0,st=0,pure=0,cst=0; f->get_virtual(&virt); f->get_intro(&intro); f->get_pure(&pure); HRESULT hs=f->get_isStatic(&st); DWORD voff=0; HRESULT hv=f->get_virtualBaseOffset(&voff); ULONGLONG len=0; f->get_length(&len);
   CComPtr<IDiaSymbol> ft,rt,ot,cp; f->get_type(&ft); if(ft){ ft->get_type(&rt); ft->get_objectPointerType(&ot);} f->get_classParent(&cp); LONG adj=0; if(ft) ft->get_thisAdjust(&adj); f->get_constType(&cst);
   printf("  dia rva %lx len %llu virt %d intro %d voff %lu(%lx) pure %d this=%ls adj %ld ret=%ls class=%ls args(",rva,len,virt,intro,voff,hv,pure,ot?tn(ot).c_str():L"-",adj,tn(rt).c_str(),cp?tn(cp).c_str():L"-");
   CComPtr<IDiaEnumSymbols> ae; if(ft&&SUCCEEDED(ft->findChildren(SymTagFunctionArgType,0,nsNone,&ae))&&ae){ CComPtr<IDiaSymbol> a; while(SUCCEEDED(ae->Next(1,&a,&got))&&got==1){ CComPtr<IDiaSymbol> at; a->get_type(&at); printf("%ls,",tn(at).c_str()); a.Release(); } }
   CComPtr<IDiaSymbol> pub; if(rva) se->findSymbolByRVA(rva,SymTagPublicSymbol,&pub); CComBSTR pn; if(pub) pub->get_name(&pn); printf(") %ls | %ls\n",na?(wchar_t*)na:L"",pn?(wchar_t*)pn:L"-"); f.Release(); } }
}
