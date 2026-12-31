"""Switches for an ablation of Sac (MIT, commit 28bc296): parts off, parameters set, residual written to a file. patch_sac.py <src dir>"""
import sys
from pathlib import Path
S = Path(sys.argv[1])
def sub(f, *pairs):
    p = next(S.rglob(f)); t = p.read_text()
    for a, b in pairs:
        assert t.count(a) == 1, (f, t.count(a), a)
        t = t.replace(a, b)
    p.write_text(t)
sub("cascade.cpp",
    ('#include "cascade.h"', '#include "cascade.h"\n#include <cstdlib>\nstatic const bool x_noltp=std::getenv("SAC_NOLTP")!=nullptr,x_nolm=std::getenv("SAC_NOLM")!=nullptr,x_nost=std::getenv("SAC_NOST")!=nullptr;'),
    ("  if (index.SearchDue()) {", "  if (!x_noltp && index.SearchDue()) {"),
    ("  p.back()=lm.Predict();", "  p.back()=x_nolm?0.0:lm.Predict();"),
    ("  if (stereo_p)\n    p[n]=stereo_p->Predict(stereo_ref);", "  if (stereo_p)\n    p[n]=x_nost?0.0:stereo_p->Predict(stereo_ref);"))
sub("pred.cpp",
    ('#include "pred.h"', '#include "pred.h"\n#include <cstdlib>\nstatic const bool x_nobias=std::getenv("SAC_NOBIAS")!=nullptr,x_nocas=std::getenv("SAC_NOCAS")!=nullptr;'),
    ("  p_lms[ch]=lms[ch].Predict();", "  p_lms[ch]=lms[ch].Predict();\n  if (x_nocas) p_lms[ch]=0.0;\n  if (x_nobias) return p_lpc[ch]+p_lms[ch];"),
    ("  be[ch].Update(val);", "  if (!x_nobias) be[ch].Update(val);"))
sub("profile.cpp",
    ('#include "profile.h"', '#include "profile.h"\n#include <cstdlib>'),
    ("  return profile.coefs.size();", '  if (const char *e=std::getenv("SAC_SET")) for (char *q=const_cast<char*>(e);*q;) { int i=(int)std::strtol(q,&q,10); if (*q) ++q; double v=std::strtod(q,&q); profile.coefs[i].vdef=(float)v; if (*q) ++q; }\n  return profile.coefs.size();'))
sub("framecoder.cpp",
    ("#include <syncstream>", "#include <syncstream>\n#include <cstdio>\n#include <cstdlib>"),
    ("  else param.k=1;", '  else param.k=std::getenv("SAC_K")?std::atoi(std::getenv("SAC_K")):1;'),
    ("      error[ch][idx]=sample-p_int;\n    });", '''      error[ch][idx]=sample-p_int;
    });
  if (const char *f=std::getenv("SAC_DUMP"); f && !optimize) {
    std::FILE *o=std::fopen(f,"ab");
    for (int ch=0;ch<numchannels_;ch++) {
      int32_t h[3]={ch,numsamples,0};
      std::vector<int64_t> v(error[ch].begin(),error[ch].begin()+numsamples);
      std::fwrite(h,4,3,o); std::fwrite(v.data(),8,v.size(),o);
    }
    std::fclose(o);
  }'''))
