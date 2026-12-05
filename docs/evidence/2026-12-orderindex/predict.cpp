// Same table, same kind of work, different predictability.
// Each step erases a live id and inserts the same id back, so the live set
// never changes. "random": victims in random order, no pattern to learn.
// "repeat": K victims in a fixed cycle, so branch history repeats.
// Slots examined are counted on an untimed mirror to show the work matches.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <vector>
#include "order_index.hpp"
#include "order_pool.hpp"
constexpr std::size_t N = 1u << 18;
OrderNode g_node{};
std::uint64_t mix(std::uint64_t x){x=(x^(x>>30))*0xbf58476d1ce4e5b9ULL;x=(x^(x>>27))*0x94d049bb133111ebULL;return x^(x>>31);}
template <std::size_t C> struct Mirror {
    std::vector<std::uint64_t> t = std::vector<std::uint64_t>(C, 0);
    std::uint64_t seen = 0;
    static std::size_t h(std::uint64_t k){return mix(k)&(C-1);}
    void ins(std::uint64_t k){std::size_t i=h(k);++seen;while(t[i]){i=(i+1)&(C-1);++seen;}t[i]=k;}
    void del(std::uint64_t k){std::size_t i=h(k);++seen;while(t[i]!=k){i=(i+1)&(C-1);++seen;}
        std::size_t hole=i,j=(i+1)&(C-1);++seen;
        while(t[j]){std::size_t m=h(t[j]);bool f=(hole<=j)?!(hole<m&&m<=j):!(hole<m||m<=j);
            if(f){t[hole]=t[j];hole=j;} j=(j+1)&(C-1);++seen;}
        t[hole]=0;}
};
template <std::size_t C> void run(unsigned pct, std::size_t K, int lists){
    const std::size_t live=C*pct/100; std::vector<double> ns, work;
    for(int s=0;s<lists;++s){
        std::mt19937_64 r(1000+s); std::vector<std::uint64_t> tr(N);
        if(K){std::vector<std::uint64_t> v(K);for(auto&x:v)x=1+r()%live;for(std::size_t i=0;i<N;++i)tr[i]=v[i%K];}
        else for(auto&x:tr)x=1+r()%live;
        auto map=std::make_unique<OrderIndex<C>>();Mirror<C> m;
        std::vector<std::uint64_t> order(live);for(std::size_t i=0;i<live;++i)order[i]=i+1;
        std::shuffle(order.begin(),order.end(),r);
        for(auto id:order){map->insert(id,&g_node);m.ins(id);}
        auto pass=[&]{std::size_t ok=0;for(auto id:tr){ok+=map->erase(id);ok+=map->insert(id,&g_node);}return ok;};
        pass(); for(auto id:tr){m.del(id);m.ins(id);}   // warm both
        m.seen=0; for(auto id:tr){m.del(id);m.ins(id);}
        auto a=std::chrono::steady_clock::now(); std::size_t ok=pass(); asm volatile("":::"memory");
        auto b=std::chrono::steady_clock::now();
        if(ok!=2*N||map->active_count()!=live){std::puts("FAIL");std::exit(1);}
        ns.push_back(std::chrono::duration<double,std::nano>(b-a).count()/N); work.push_back(double(m.seen)/N);
    }
    double wm=0;for(double w:work)wm+=w;wm/=lists; double nm=0;for(double x:ns)nm+=x;nm/=lists;
    std::sort(ns.begin(),ns.end());
    std::printf("slots=%7zu load=%2u%% %-10s slots_checked=%.2f  mean=%.1f ns median=%.1f  [%.1f..%.1f]\n",C,pct,K?("repeat"):"random",wm,nm,ns[lists/2],ns.front(),ns.back());
}
int main(){
    for(int rep=0;rep<2;++rep){ std::printf("--- pass %d\n",rep+1);
        for(unsigned p:{1u,45u}){run<2048>(p,0,21);run<2048>(p,16,101);run<2048>(p,32,101);}
        for(unsigned p:{1u,45u}){run<131072>(p,0,21);run<131072>(p,16,101);run<131072>(p,32,101);}
    }
}
