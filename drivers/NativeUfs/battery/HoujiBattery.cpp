// SPDX-License-Identifier: BSD-2-Clause-Patent
// PMIC GLINK publisher. It never issues charger SET requests. Missing/stale
// readings withdraw the source instead of manufacturing an empty battery.
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/clock.h>
#include "HoujiAdsp.h"
#include "HoujiBattmgr.h"
#include "HoujiBatteryPolicy.h"
static int32_t gHoujiBatteryTempMc = (int32_t)(-2147483647 - 1);
extern "C" {
volatile int32_t houji_battery_stats[16];
int32_t houji_battery_temperature_mc(void) { return __atomic_load_n(&gHoujiBatteryTempMc, __ATOMIC_ACQUIRE); }
void houji_dwc3_vbus(int online);
}
namespace {
uint64_t nowMs() {uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000000;}
constexpr unsigned kRing=16,kMessage=64;
}
class HoujiBatterySource:public IOPMPowerSource {
    OSDeclareDefaultStructors(HoujiBatterySource)
    void number(const char *key,int32_t value) {
        const OSSymbol *s=OSSymbol::withCString(key);OSNumber *n=OSNumber::withNumber((uint64_t)(uint32_t)value,32);
        if(s && n)setPSProperty(s,n);if(n)n->release();if(s)s->release();
    }
    void boolean(const char *key,bool value) {
        const OSSymbol *s=OSSymbol::withCString(key);
        if(s){setPSProperty(s,value?kOSBooleanTrue:kOSBooleanFalse);s->release();}
    }
    void erase(const char *key) {
        if((properties && properties->getObject(key)) || getProperty(key)) {
            if(properties)properties->removeObject(key);removeProperty(key);settingsChangedSinceUpdate=true;
        }
    }
    void optional(const HoujiBattmgr &b,unsigned field,const char *key,int divisor) {
        if(b.valid&(1u<<field))number(key,b.value[field]/divisor);else erase(key);
    }
public:
    void apply(const HoujiBattmgr &b) {
        HoujiBatteryState st={};
        houji_battery_derive_state(&b,&st);
        setBatteryInstalled(st.battery_installed!=0);
        setExternalConnected(st.external_connected!=0);
        setExternalChargeCapable(st.external_charge_capable!=0);
        boolean("AppleRawExternalConnected",st.raw_external_connected!=0);
        setIsCharging(st.is_charging!=0);
        setCurrentCapacity(st.current_capacity);setMaxCapacity(st.max_capacity);
        boolean("FullyCharged",st.fully_charged!=0);
        setAtWarnLevel(st.at_warn_level!=0);
        setAtCriticalLevel(st.at_critical_level!=0);
        optional(b,HoujiBmVoltage,"Voltage",1000);optional(b,HoujiBmTemperature,"Temperature",1);
        optional(b,HoujiBmCycles,"CycleCount",1);optional(b,HoujiBmCharge,"AppleRawCurrentCapacity",1000);
        optional(b,HoujiBmFull,"AppleRawMaxCapacity",1000);optional(b,HoujiBmFull,"NominalChargeCapacity",1000);
        optional(b,HoujiBmDesign,"DesignCapacity",1000);
        if(st.has_amperage){setAmperage(st.amperage_ma);number("InstantAmperage",st.amperage_ma);}
        else{erase("Amperage");erase("InstantAmperage");}
        erase("TimeRemaining");erase("ErrorCondition");
        updateStatus();
    }
    void invalidate() {
        const char *keys[]={"CurrentCapacity","MaxCapacity","Voltage","Temperature","CycleCount",
          "AppleRawCurrentCapacity","AppleRawMaxCapacity","NominalChargeCapacity","DesignCapacity",
          "ExternalConnected","ExternalChargeCapable","AppleRawExternalConnected",
          "IsCharging","FullyCharged","AtWarnLevel","AtCriticalLevel","Amperage","InstantAmperage"};
        for(const char *key:keys)erase(key);
        OSSymbol *error=const_cast<OSSymbol *>(OSSymbol::withCString("Unavailable"));
        if(error){setErrorCondition(error);error->release();}updateStatus();
    }
};
OSDefineMetaClassAndStructors(HoujiBatterySource,IOPMPowerSource)

class HoujiBatteryManager:public OSObject {
    OSDeclareDefaultStructors(HoujiBatteryManager)
    IOWorkLoop *loop=nullptr;
    IOTimerEventSource *timer=nullptr;
    IOInterruptEventSource *inbox=nullptr;
    IOSimpleLock *lock=nullptr;
    HoujiAdspChannel *channel=nullptr;
    HoujiBatterySource *source=nullptr;
    HoujiBattmgr bm={};
    struct Packet {unsigned generation,length;uint8_t data[kMessage];};
    Packet ring[kRing];unsigned head=0,count=0,generation=0,handledGeneration=0;
    bool up=false,wasUp=false,faulted=false,loggedOnce=false;
    unsigned disabled=0,consecutiveTimeouts=0;
    uint64_t deadline=0,nextRefresh=0,lastLogMs=0;
    int32_t lastLogPct=-1,lastLogStatus=-1,lastLogUsb=-1,lastUsbVbus=-1;
    int32_t wantBlank=0,sentBlank=-1;
    static void state(void *ctx,int online) {
        auto self=static_cast<HoujiBatteryManager *>(ctx);
        IOSimpleLockLock(self->lock);self->up=online!=0;++self->generation;
        self->head=self->count=0;IOSimpleLockUnlock(self->lock);
        self->inbox->interruptOccurred(nullptr,nullptr,0);
    }
    static void receive(void *ctx,const uint8_t *data,uint32_t length) {
        auto self=static_cast<HoujiBatteryManager *>(ctx);
        IOSimpleLockLock(self->lock);
        if(self->up && length<=kMessage && self->count<kRing) {
            auto &packet=self->ring[(self->head+self->count)%kRing];
            packet.generation=self->generation;packet.length=length;memcpy(packet.data,data,length);++self->count;
        }else houji_battery_stats[10]++;
        IOSimpleLockUnlock(self->lock);self->inbox->interruptOccurred(nullptr,nullptr,0);
    }
    void withdraw() {
        if(!source)return;
        IOLog("HOUJI BATTERY LIVE: withdraw up=%d fault=%d err=%u tmo=%u cyc=%u gen=%u\n",
            wasUp?1:0,faulted?1:0,(unsigned)bm.errors,(unsigned)bm.timeouts,
            (unsigned)bm.cycles,handledGeneration);
        loggedOnce=false;
        source->invalidate();
        if(source->terminate(kIOServiceRequired)){source->release();source=nullptr;}
        __atomic_store_n(&gHoujiBatteryTempMc, (int32_t)(-2147483647 - 1), __ATOMIC_RELEASE);
        houji_battery_stats[0]=wasUp?3:2;
    }
    void publish(uint64_t now) {
        if(!houji_battmgr_fresh(&bm,now) || !wasUp || faulted){withdraw();return;}
        if(!source) {
            auto next=new HoujiBatterySource;
            if(!next)return;
            if(!next->init()){next->release();return;}
            IOService *platform=IOService::getPlatform();
            if(!platform || !next->attach(platform)){next->release();return;}
            if(!next->start(platform)){next->detach(platform);next->release();return;}
            next->apply(bm);next->registerService();source=next;
        }else source->apply(bm);
        houji_battery_stats[0]=4;houji_battery_stats[1]=bm.value[HoujiBmCapacity];
        houji_battery_stats[2]=bm.value[HoujiBmStatus];houji_battery_stats[3]=bm.value[HoujiBmUsbOnline];
        houji_battery_stats[4]=bm.valid;
        __atomic_store_n(&gHoujiBatteryTempMc, (bm.valid&(1u<<HoujiBmTemperature)) ? (bm.value[HoujiBmTemperature]*10) : (int32_t)(-2147483647 - 1), __ATOMIC_RELEASE);
        HoujiBatteryState st={};
        houji_battery_derive_state(&bm,&st);
        const int32_t pct=(int32_t)st.current_capacity;
        const int32_t status=bm.value[HoujiBmStatus];
        const int32_t usb=bm.value[HoujiBmUsbOnline];
        if((bm.valid&(1u<<HoujiBmUsbOnline)) && usb!=lastUsbVbus) {
            lastUsbVbus=usb;
            houji_dwc3_vbus(usb!=0);
        }
        if(!loggedOnce || pct!=lastLogPct || status!=lastLogStatus || usb!=lastLogUsb ||
           (now>=lastLogMs && now-lastLogMs>=30000)) {
            loggedOnce=true;lastLogMs=now;lastLogPct=pct;lastLogStatus=status;lastLogUsb=usb;
            IOLog("HOUJI BATTERY LIVE: pub=1 pct=%d raw=%d status=%d usb=%d ext=%d mv=%d ma=%d temp=%d chg=%d full=%d cyc=%u resp=%u err=%u tmo=%u notif=%u fault=%d gen=%u\n",
                (int)pct,(int)bm.value[HoujiBmCapacity],(int)status,(int)usb,(int)st.external_connected,
                (int)(bm.value[HoujiBmVoltage]/1000),(int)st.amperage_ma,(int)bm.value[HoujiBmTemperature],
                (int)(bm.value[HoujiBmCharge]/1000),(int)(bm.value[HoujiBmFull]/1000),
                (unsigned)bm.cycles,(unsigned)bm.responses,(unsigned)bm.errors,
                (unsigned)bm.timeouts,(unsigned)bm.notifications,faulted?1:0,handledGeneration);
        }
    }
    void pump(uint64_t now) {
        if(!wasUp || faulted || bm.awaiting)return;
        while(bm.active && bm.cursor<HoujiBmFields && (disabled&(1u<<bm.cursor)))
            if(!houji_battmgr_skip_optional(&bm,now))break;
        if(!bm.active){publish(now);nextRefresh=now+5000;return;}
        uint8_t request[HOUJI_BM_REQUEST_BYTES];uint32_t size=houji_battmgr_request(&bm,request);
        if(!size)return;
        if(houji_adsp_send(channel,request,size)) {
            // Refused send and stale channel are not a successful sample.
            ++houji_battery_stats[11];faulted=true;houji_battmgr_disconnect(&bm);withdraw();return;
        }
        deadline=now+5000;
    }
    void service() {
        const uint64_t now=nowMs();unsigned gen;bool online;int32_t targetBlank;
        IOSimpleLockLock(lock);gen=generation;online=up;targetBlank=wantBlank;IOSimpleLockUnlock(lock);
        if(gen!=handledGeneration) {
            handledGeneration=gen;wasUp=online;faulted=false;disabled=0;consecutiveTimeouts=0;sentBlank=-1;
            houji_battmgr_disconnect(&bm);withdraw();
            if(online) {
                uint8_t subscribe[28];houji_battmgr_subscribe(subscribe);
                if(houji_adsp_send(channel,subscribe,sizeof(subscribe)))++houji_battery_stats[11];
                houji_battmgr_begin(&bm);pump(now);
            }
        }
        if(wasUp && !faulted && targetBlank!=sentBlank) {
            uint8_t blankMsg[HOUJI_BM_REQUEST_BYTES];
            houji_battmgr_set_fb_blank(blankMsg,(uint32_t)targetBlank);
            const int sendRc=houji_adsp_send(channel,blankMsg,sizeof(blankMsg));
            if(sendRc) {
                ++houji_battery_stats[11];
                IOLog("HOUJI BATTERY FB-BLANK: send blank=%d failed rc=%d\n",(int)targetBlank,sendRc);
            } else {
                sentBlank=targetBlank;
                IOLog("HOUJI BATTERY FB-BLANK: sent blank=%d\n",(int)targetBlank);
            }
        }
        for(unsigned i=0;i<kRing;i++) {
            Packet packet={};bool have=false;
            IOSimpleLockLock(lock);
            if(count){packet=ring[head];head=(head+1)%kRing;--count;have=true;}
            IOSimpleLockUnlock(lock);if(!have)break;
            if(packet.generation!=handledGeneration || !wasUp || faulted)continue;
            int result=houji_battmgr_receive(&bm,packet.data,packet.length,now);
            if(result==HoujiBmAck){
                IOLog("HOUJI BATTERY FB-BLANK: ack prop=0x%x ret=%u\n",(unsigned)bm.last_ack_prop,(unsigned)bm.last_ack_ret);
                continue;
            }
            if(result==HoujiBmNotification && !bm.active)houji_battmgr_begin(&bm);
            if(result){consecutiveTimeouts=0;publish(now);pump(now);}
        }
        if(wasUp && !faulted && bm.awaiting && now>=deadline) {
            unsigned field=bm.cursor;houji_battmgr_timeout(&bm,now);
            if(HOUJI_BM_REQUIRED&(1u<<field)) {
                ++consecutiveTimeouts;
                IOLog("HOUJI BATTERY: required field=%u timeout #%u cyc=%u\n", field, consecutiveTimeouts, (unsigned)bm.cycles);
                houji_adsp_log_state("batt-tmo");
                if(consecutiveTimeouts>=3u) {
                    faulted=true;houji_battmgr_disconnect(&bm);withdraw();
                } else {
                    // Abort this cycle and allow stale reply to drain before retrying.
                    bm.active=0;bm.awaiting=0;nextRefresh=now+2000;
                }
            }else {disabled|=1u<<field;pump(now);}
        }
        if(wasUp && !faulted && !bm.active && now>=nextRefresh){houji_battmgr_begin(&bm);pump(now);}
        publish(now);
        houji_battery_stats[5]=bm.responses;houji_battery_stats[6]=bm.errors;
        houji_battery_stats[7]=bm.timeouts;houji_battery_stats[8]=bm.cycles;
        houji_battery_stats[9]=bm.ignored;houji_battery_stats[12]=disabled;
        houji_battery_stats[13]=faulted;houji_battery_stats[14]=handledGeneration;
        timer->setTimeoutMS(1000);
    }
    static void input(OSObject *owner,IOInterruptEventSource *,int) {
        static_cast<HoujiBatteryManager *>(owner)->service();
    }
    static void tick(OSObject *owner,IOTimerEventSource *) {
        static_cast<HoujiBatteryManager *>(owner)->service();
    }
public:
    bool init() override {return OSObject::init();}
    void setDisplayBlank(int blank) {
        const int32_t next=blank?1:0;
        bool changed=false;
        IOSimpleLockLock(lock);
        if(wantBlank!=next){wantBlank=next;changed=true;}
        IOSimpleLockUnlock(lock);
        if(changed && inbox)inbox->interruptOccurred(nullptr,nullptr,0);
    }
    bool activate() {
        lock=IOSimpleLockAlloc();loop=IOWorkLoop::workLoop();
        if(!lock || !loop)return false;
        inbox=IOInterruptEventSource::interruptEventSource(this,input);
        timer=IOTimerEventSource::timerEventSource(this,tick);
        if(!inbox || !timer || loop->addEventSource(inbox)!=kIOReturnSuccess ||
           loop->addEventSource(timer)!=kIOReturnSuccess)return false;
        inbox->enable();houji_battmgr_init(&bm);
        static const HoujiAdspClient client={state,receive};
        channel=houji_adsp_channel("PMIC_RTR_ADSP_APPS",256,8,0,&client,this);
        if(!channel)return false;
        houji_battery_stats[0]=2;timer->setTimeoutMS(1000);return true;
    }
};
OSDefineMetaClassAndStructors(HoujiBatteryManager,OSObject)
static HoujiBatteryManager *gBatteryManager=nullptr;
extern "C" void houji_battery_start(void) {
    if(gBatteryManager)return;
    HoujiBatteryManager *manager=new HoujiBatteryManager;
    // Retain once initialized: callbacks registered with transport outlive the
    // startup function. Failure is bounded and reported; no source is published.
    if(!manager || !manager->init() || !manager->activate()){houji_battery_stats[0]=-1;return;}
    gBatteryManager=manager;
}
extern "C" void houji_battery_set_display_blank(int blank) {
    if(gBatteryManager)gBatteryManager->setDisplayBlank(blank);
}
