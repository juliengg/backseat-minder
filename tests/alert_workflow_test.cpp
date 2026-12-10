#include <cassert>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include "alert_workflow.h"
using namespace alert;
constexpr char emergency_call_number[] = "+15550100123";
static Workflow make() {
    Workflow w; w.config.emergency_call_enabled=true;
    std::strcpy(w.config.emergency_call_number, emergency_call_number);
    for(unsigned i=0;i<4;++i) std::snprintf(w.config.numbers[i],32,"+1555123456%u",i);
    w.tick(0,false,true,true); // Qualify the driver before timeline tests.
    return w;
}
static unsigned drain(Workflow &w, Kind kind) {
    unsigned n=0; Action a;
    while(w.next(a)) { assert(a.kind==kind); assert(cellular::valid_message(a.message)); w.submitted(a.kind); ++n; }
    return n;
}
int main() {
    // Restored elapsed time uses a separate offset, never a negative boot timestamp.
    auto original=make();original.tick(1000,true,false,true);
    original.submitted(Kind::Text);
    auto saved=original.checkpoint(176000,false);
    auto resumed=make();assert(resumed.restore(saved,5));
    assert(resumed.state==State::Active && resumed.elapsed(5)==175000);
    Action resume_action;assert(!resumed.next(resume_action));
    resumed.tick(5005,true,false,true);assert(resumed.stage==2);
    assert(drain(resumed,Kind::Text)==4);
    saved=resumed.checkpoint(125005,false); // 300 seconds total.
    resumed=make();assert(resumed.restore(saved,0));resumed.tick(0,true,false,true);
    assert(resumed.elapsed(0)==300000 && resumed.stage==3);
    assert(resumed.next(resume_action) && resume_action.kind==Kind::Horn);
    resumed.submitted(Kind::Horn);
    resumed.submitted(Kind::Call); // Persist an attempted/uncertain call.
    saved=resumed.checkpoint(0,false);
    resumed=make();assert(resumed.restore(saved,0));assert(resumed.call_attempted);
    assert(!resumed.forecast_valid);
    auto invalid=saved;invalid.queued=10;assert(!resumed.restore(invalid,0));
    invalid=saved;invalid.version=99;assert(!resumed.restore(invalid,0));
    Workflow boot; Action pending;
    assert(boot.state==State::Suppressed && !std::strcmp(boot.state_name(),"suppressed"));
    boot.tick(0,true,false,true); assert(boot.state==State::Suppressed && !boot.next(pending));
    boot.tick(600000,true,false,true); assert(boot.state==State::Suppressed);
    boot.tick(600001,false,false,true); assert(boot.state==State::Suppressed); // Checking/failed scanner.
    boot.tick(600002,false,true,false); assert(boot.state==State::NotArmed);
    assert(!std::strcmp(boot.state_name(),"not_armed"));
    boot.tick(600003,false,true,true); assert(boot.state==State::Armed);
    assert(!std::strcmp(boot.state_name(),"armed"));
    boot.tick(600004,true,false,true); assert(boot.state==State::Active);
    assert(!std::strcmp(boot.state_name(),"active"));
    boot=Workflow{}; boot.tick(0,false,true,true); assert(boot.state==State::Armed);
    boot.tick(1,false,true,false); assert(boot.state==State::NotArmed);
    boot.tick(2,true,false,false); assert(boot.state==State::NotArmed);
    boot.tick(3,true,false,true); assert(boot.state==State::Active); // Driver already qualified this boot.
    boot.cancel(); boot.tick(4,false,true,false); assert(boot.state==State::NotArmed);
    auto w=make(); Action a;
    w.tick(0,false,true,true); assert(w.state==State::Armed);
    w.tick(0,false,false,true); assert(w.state==State::Armed); // Unknown beacon isn't AWAY.
    w.tick(1000,true,false,true); assert(w.state==State::Active);
    assert(drain(w,Kind::Text)==1);
    for(uint64_t t=0;t<=177000;t+=3000) { w.sample(1000+t,80+float(t)/60000,true); w.tick(1000+t,true,false,true); }
    assert(w.forecast_valid && std::fabs(w.slope_f_per_min-1)<.001);
    assert(!w.next(a));
    w.sample(181000,83,true); w.tick(181000,true,false,true);
    assert(w.stage==2 && drain(w,Kind::Text)==4);
    assert(std::fabs(w.forecast_f-90)<.001);
    w.tick(300999,true,false,true); assert(!w.next(a));
    w.tick(301000,true,false,true); assert(w.next(a)&&a.kind==Kind::Horn);
    w.submitted(a.kind); assert(drain(w,Kind::Text)==4);
    w.tick(600000,true,false,false); assert(w.state==State::Active); // Sensor loss alone cannot cancel.
    w.tick(600001,false,true,false); w.tick(605002,false,true,false); assert(w.state==State::NotArmed);
    assert(!w.next(a)); w.tick(610003,false,true,false); w.tick(615004,false,true,false); assert(w.state==State::NotArmed);

    w=make(); w.tick(1000,true,false,true); drain(w,Kind::Text);
    for(uint64_t t=0;t<=180000;t+=3000) w.sample(1000+t,90+2*float(t)/60000,true);
    w.tick(181000,true,false,true);
    assert(std::fabs(w.forecast_f-110)<.001);
    assert(w.next(a)&&a.kind==Kind::Call&&!std::strcmp(a.number,emergency_call_number));
    w.submitted(a.kind); assert(w.call_attempted); drain(w,Kind::Text);
    for(uint64_t t=183000;t<240000;t+=3000) {w.sample(1000+t,110,true);w.tick(1000+t,true,false,true);assert(!w.next(a));}
    w.cancel(); assert(w.state==State::Suppressed&&!w.next(a));
    w.tick(400000,true,false,true); assert(w.state==State::Suppressed);
    w.tick(400001,false,false,true); assert(w.state==State::Suppressed); // Unknown isn't return.
    w.tick(400002,false,true,true); assert(w.state==State::Armed); // STOP clears with a passenger present.
    w.tick(400003,true,false,true); assert(w.state==State::Active); // Next departure escalates.

    w=make(); w.tick(0,true,false,true); drain(w,Kind::Text);
    for(uint64_t t=0;t<=180000;t+=3000) w.sample(t,83+float(t)/60000*2,true);
    w.tick(180000,true,false,true); assert(std::fabs(w.forecast_f-103)<.001); assert(drain(w,Kind::Text)==4);
    w.sample(183000,NAN,false); w.tick(183000,true,false,true); assert(!w.forecast_valid&&!w.next(a));
    w.sample(186000,INFINITY,true); assert(!w.forecast_valid);
    w.sample(200000,90,true); w.tick(211000,true,false,true); assert(!w.forecast_valid);
    w=make(); w.config.emergency_call_enabled=false;w.tick(0,true,false,true);drain(w,Kind::Text);
    for(uint64_t t=0;t<=180000;t+=3000) w.sample(t,100+float(t)/60000,true);
    w.tick(180000,true,false,true);assert(drain(w,Kind::Text)==4);assert(!w.call_attempted);
    for (const char *number : {"", "invalid"}) {
        w=make(); std::strcpy(w.config.emergency_call_number,number);
        w.tick(0,true,false,true); drain(w,Kind::Text);
        for(uint64_t t=0;t<=180000;t+=3000) w.sample(t,100+float(t)/60000,true);
        w.tick(180000,true,false,true);
        assert(w.forecast_f>FORECAST_THRESHOLD_F && drain(w,Kind::Text)==4 && !w.call_attempted);
    }
    w=make();w.tick(0,true,false,true);drain(w,Kind::Text);
    for(uint64_t t=0;t<=180000;t+=3000) w.sample(t,84+float(t)/60000*2,true);
    w.tick(180000,true,false,true);assert(w.forecast_f==104.0f);assert(drain(w,Kind::Text)==4);
    // A passenger can remain detected when the driver returns. Require a full
    // 15 seconds and a fresh forecast, then allow the next departure to alert.
    w=make(); w.tick(0,true,false,true); drain(w,Kind::Text);
    for(uint64_t t=0;t<=30000;t+=3000) w.sample(t,80,true);
    w.tick(30000,false,true,true);
    w.sample(44999,80,true); w.tick(44999,false,true,true);
    assert(w.state==State::Active);
    w.tick(45000,false,true,true);
    assert(w.state==State::Armed && !w.next(a));
    w.tick(45001,false,true,true); assert(w.state==State::Armed);
    w.tick(45002,true,false,true); assert(w.state==State::Active);
    assert(w.started==45002 && drain(w,Kind::Text)==1 && !w.call_attempted);

    // Losing qualified NEAR (including an unknown/checking beacon) restarts
    // the return timer. Count correctly even if return starts at time zero.
    w=make(); w.tick(0,true,false,true); drain(w,Kind::Text);
    for(uint64_t t=0;t<=30000;t+=3000) w.sample(t,80,true);
    w.tick(30000,false,true,true); w.tick(44000,false,false,true);
    w.sample(45000,80,true); w.tick(45000,false,true,true);
    w.sample(59999,80,true); w.tick(59999,false,true,true);
    assert(w.state==State::Active);
    w.tick(60000,false,true,true); assert(w.state==State::Armed);

    // Below is strict. Missing, stale, invalid, equal and hot forecasts cannot
    // authorize cancellation with the passenger still detected.
    for(float temperature : {80.0f,104.0f,110.0f}) {
        w=make(); w.tick(0,true,false,true); drain(w,Kind::Text);
        w.tick(0,false,true,true); w.tick(15000,false,true,true);
        assert(w.state==State::Active); // No forecast yet.
        for(uint64_t t=15000;t<=45000;t+=3000) w.sample(t,temperature,true);
        w.tick(56000,false,true,true); assert(w.state==State::Active); // Stale.
        w.sample(57000,temperature,true); w.sample(58000,NAN,false);
        w.tick(58000,false,true,true); assert(w.state==State::Active);
        w.sample(60000,temperature,true); w.tick(60000,false,true,true);
        assert(w.state==(temperature<104 ? State::Armed : State::Active));
    }

    assert(stop_text(" STOP\r\n")&&stop_text("sToP")&&!stop_text("stop now")&&!stop_text(nullptr)&&!stop_text("st"));
    assert(cellular::valid_call_number("933")&&!cellular::valid_number("933"));
    assert(cellular::valid_call_number("911") && !cellular::valid_number("911"));
    puts("PASS: alert timeline, beacon gating, rolling device regression, forecast threshold, one call, cancel/suppression/rearm");
}
