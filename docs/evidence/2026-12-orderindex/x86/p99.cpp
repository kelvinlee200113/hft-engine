// x86 only. Per-event cost of the book, in rdtsc ticks, on the simulator trace.
// Reuses the trace and book variants from bench_variants.cpp (BOOK_VARIANT).
// Each event is timed alone: lfence;rdtsc;lfence | event | rdtscp;lfence.
// The fences stop overlap between neighbouring events, so these values are
// higher than the batch averages. "empty" is the same timing with no work.
#include "bench_variants.cpp"
#include <x86intrin.h>
#include <cstdio>
static inline std::uint64_t t_begin(){ _mm_lfence(); const auto t=__rdtsc(); _mm_lfence(); return t; }
static inline std::uint64_t t_end(){ unsigned a; const auto t=__rdtscp(&a); _mm_lfence(); return t; }
static void report(const char* n, std::vector<std::uint32_t>& v, double ns){
    std::sort(v.begin(),v.end());
    const auto q=[&](double p){return double(v[std::min(v.size()-1,std::size_t(p*double(v.size())))])/ns;};
    std::printf("%s p50=%.1f p90=%.1f p99=%.1f p99.9=%.1f p99.99=%.1f max=%.1f\n",n,q(.5),q(.9),q(.99),q(.999),q(.9999),double(v.back())/ns);
}
int main(){
    const auto c0=std::chrono::steady_clock::now(); const auto r0=__rdtsc();
    while(std::chrono::steady_clock::now()-c0<std::chrono::milliseconds(300)){}
    const double ns=double(__rdtsc()-r0)/std::chrono::duration<double,std::nano>(std::chrono::steady_clock::now()-c0).count();
    const Trace t=simulator_trace();
    std::vector<std::uint32_t> v(t.timed.size());
    for(auto& x:v){const auto a=t_begin(); asm volatile("":::"memory"); x=std::uint32_t(t_end()-a);}
    report("empty " VARIANT_NAME,v,ns);
    auto book=std::make_unique<LimitOrderBook>(); book->warmup();
    if(apply(*book,t.setup)!=t.setup.size()) {std::puts("FAIL setup");return 1;}
    std::size_t ok=0;
    for(std::size_t i=0;i<t.timed.size();++i){
        const MarketEvent& ev=t.timed[i];
        const auto a=t_begin();
        ok+=std::size_t(ev.op==MarketOp::Add?book->add_order(ev.side,ev.price_idx,ev.qty,ev.order_id):book->cancel_order(ev.order_id));
        asm volatile("":::"memory");
        v[i]=std::uint32_t(t_end()-a);
    }
    if(ok!=t.timed.size()||book->index_active_count()!=t.live){std::puts("FAIL end");return 1;}
    report("all   " VARIANT_NAME,v,ns);
    // Split by type needs per-event ticks before sorting; rerun on a fresh book.
    std::printf("digest %llu\n",(unsigned long long)digest(*book));
}
