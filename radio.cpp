#include <windows.h>
#include <Xinput.h>
#include <array>
#include <deque>
#include <cstdio>
#include <string>
#include <vector>
#include <utility>
#include <cwctype>
#include <cstring>
#include <optional>
#include "callouts.hpp"
#include "patrol.hpp"
#include "mdt.hpp"
#include "patrol-audio.hpp"
#include "renderer/api.h"
#include <algorithm>

static TownDispatch& dispatch() {
    static TownDispatch pool;
    return pool;
}

enum class State { Off, Available, Busy, Offer, EnRoute, Scene, Reported };
enum class Page { Radio, Tools, Coordinates, Dial, Patrol, Fleet, Armory, Locker, Workshop, Notebook, Board, MDT, Traffic, Requests, Dialogue, Transmissions, Custody, StationServices, Occupants, Hotkeys };
enum class Tool { None, Show, ShowH, Copy, CopyH, Waypoint, Station, Coordinates, Paste, Submit, Log, Dial, Character, Navigate, PatrolAction, FollowLead, FileLocally, Interview, InspectVehicle, DriverReport, FileOffline, ReadEntry, PreviewCall, Disposition, StandDown, Empty, Terminal, DialogueChoice, ReadTransmission, EditBinding };
static constexpr wchar_t dialCharacters[]=L"0123456789-.,<";
static size_t dialIndex;
static Page menu=Page::Radio;
struct Choice { const wchar_t* label; State next{}; const char* event=""; Tool tool=Tool::None; int arg=0; uint64_t key=0; };
namespace terminal {
static std::vector<Choice> rows;
static std::wstring heading;
static const wchar_t* detail();
static bool key(UINT);
static bool editing();
static void open();
static void cancelLicenseRequest();
}
static Choice link(const wchar_t* name,Page next) { return {name,{},"",Tool::Navigate,int(next)}; }
static Choice action(const wchar_t* name,patrol::Action cmd,uint64_t key=0) { return {name,{},"",Tool::PatrolAction,int(cmd),key}; }
#include "dialogue-menu.inc"
static Page requestsOrigin=Page::Radio,dialogueOrigin=Page::Patrol;
static patrolAudio::Radio radioAudio;
static std::deque<std::wstring> radioTraffic;
static std::vector<std::wstring> trafficSnapshot;
static std::vector<Choice> transmissionRows;
static void logTransmission(const std::wstring& line) {
    if(line.empty()) return;
    SYSTEMTIME t{};GetLocalTime(&t);
    wchar_t stamp[12]{};swprintf_s(stamp,L"%02u:%02u  ",t.wHour,t.wMinute);
    radioTraffic.push_front(stamp+line);
    if(radioTraffic.size()>24) radioTraffic.pop_back();
}
static void refreshTransmissions() {
    trafficSnapshot.assign(radioTraffic.begin(),radioTraffic.end());
    transmissionRows.clear();
    for(size_t i=0;i<trafficSnapshot.size();++i)
        transmissionRows.push_back({trafficSnapshot[i].c_str(),{},"",Tool::ReadTransmission,static_cast<int>(i)});
    if(transmissionRows.empty()) transmissionRows.push_back({L"No transmissions this shift",{},"",Tool::ReadTransmission,-1});
}
struct CaseEntry { std::wstring subject, outcome; };
static std::deque<CaseEntry> notebook;
static std::vector<Choice> notebookRows,boardRows;
static std::wstring subjectOf(const TownCall& call) {
    switch(call.incident) {
        case Incident::Shooting: return L"Shots fired";
        case Incident::Pursuit: return L"Stolen car";
        case Incident::StoreAlarm: return L"Store alarm";
        case Incident::Medical: return L"Medical assist";
        case Incident::Report: break;
    }
    std::wstring report=call.report;
    return report.substr(0,report.find(L'.'));
}
static void refreshBoard() {
    static const auto labels=[]{
        std::array<std::wstring,std::size(keyLentoCalls)> result;
        for(size_t i=0;i<result.size();++i) result[i]=subjectOf(keyLentoCalls[i]);
        return result;
    }();
    boardRows.clear();
    for(size_t i=0;i<labels.size();++i)
        if(keyLentoCalls[i].incident!=Incident::Report)
            boardRows.push_back({labels[i].c_str(),{},"",Tool::PreviewCall,int(i)});
}
static const TownCall* followUpStop;
static const wchar_t* filedOutcome;
static bool interviewed;
static bool clearFailed;
static const TownCall& stop() { return followUpStop ? *followUpStop : dispatch().active(); }
static unsigned offerSeconds=90;
static ULONGLONG nextOffer;
static bool endingShift;
static unsigned shiftIDs=0,shiftCleared=0,shiftIntakes=0,shiftPursuits=0;
static ULONGLONG shiftStarted=0;
static std::wstring lastReport;
static std::optional<gps::Point> assignedWaypoint;
static std::wstring routeDistance;
static bool clearingArrivalRoute;
static bool clearingBookedCall;
static bool spawnLogged;
static void refreshNotebook() {
    notebookRows.clear();
    for (size_t i=0;i<notebook.size();++i)
        notebookRows.push_back({notebook[i].subject.c_str(),{},"",Tool::ReadEntry,int(i)});
    if(notebookRows.empty()) notebookRows.push_back({L"No cleared calls yet",{},"",Tool::ReadEntry,-1});
}
using IncidentReader=patrol::IncidentStatus (*)(const char*);
static const std::vector<Choice>& hotkeyRows();
static const std::vector<Choice>& choices(State state,IncidentReader readIncident=patrol::incidentStatus) {
    if(menu==Page::Hotkeys) return hotkeyRows();
    if(menu==Page::MDT) return terminal::rows;
    if(menu==Page::Dialogue) return conversationMenu::choices();
    if(menu==Page::Transmissions) return transmissionRows;
    static const Choice mdtLink=link(L"Mobile data terminal",Page::MDT);
    static const Choice notes=link(L"Shift notebook",Page::Notebook);
    if(menu==Page::Notebook) return notebookRows;
    if(menu==Page::Board) return boardRows;
    static const Choice patrolLink=link(L"Police services",Page::Patrol);
    using A=patrol::Action;
    static const Choice units=link(L"Request assistance",Page::Requests);
    static const Choice talk=link(L"Talk to person",Page::Dialogue);
    static const std::vector<Choice> assistance{
        action(L"Patrol backup",A::RequestGround),action(L"Airship",A::RequestAir),
        action(L"EMS",A::RequestEMS),action(L"Fire department",A::RequestFire),
        action(L"Mark vehicle for tow",A::MarkTowVehicle),action(L"Tow truck",A::Tow),action(L"Flatbed",A::Flatbed),action(L"Coroner",A::Coroner),
        link(L"Radio traffic",Page::Transmissions),action(L"Dismiss responding units",A::DismissResponders),
        action(L"Cancel recovery",A::CancelRecovery)};
    if(menu==Page::Requests) return assistance;
    static const Choice stopLink=link(L"Traffic stop",Page::Traffic);
    static const auto askID=action(L"Ask for ID",A::AskID);
    static const Choice custodyLink=link(L"Custody and transport",Page::Custody);
    static const Choice stationServices=link(L"Station services",Page::StationServices);
    static const Choice hotkeys=link(L"Hotkeys",Page::Hotkeys);
    static const std::vector<Choice> stopOptions{action(L"Pull over vehicle ahead",A::TrafficStop),askID,talk,
        link(L"Occupants and searches",Page::Occupants),units,mdtLink,action(L"End traffic stop",A::EndTrafficStop)};
    static const std::vector<Choice> occupants{action(L"Order driver out",A::DriverOut),action(L"Order passengers out",A::PassengersOut),
        action(L"Search stopped vehicle",A::SearchVehicle),action(L"Search stopped occupants",A::SearchOccupants),action(L"Mark vehicle for tow",A::MarkTowVehicle)};
    if(menu==Page::Occupants) return occupants;
    if(menu==Page::Traffic) return stopOptions;
    static const std::vector<Choice> police{askID,talk,action(L"Order to freeze",A::Freeze),custodyLink,stationServices,mdtLink,hotkeys};
    static const std::vector<Choice> custody{action(L"Cuff subject",A::Cuff),action(L"Search stopped subject",A::Search),
        action(L"Start / stop drag",A::Drag),action(L"Put in car",A::Seat),action(L"Request prisoner pickup",A::Pickup),
        action(L"Book at jail intake",A::Book),action(L"Release subject",A::Release)};
    static const std::vector<Choice> facilities{link(L"Vehicle motor pool",Page::Fleet),link(L"Vehicle workshop",Page::Workshop),link(L"Armory",Page::Armory),link(L"Locker",Page::Locker)};
    if(menu==Page::Custody) return custody;
    if(menu==Page::StationServices) return facilities;
    if(menu==Page::Patrol) return police;
    static const std::vector<Choice> workshop{action(L"Next livery",A::NextLivery),action(L"Fit patrol livery",A::Livery),
        action(L"Paint: Patrol white",A::Paint,0),action(L"Paint: Midnight black",A::Paint,1),
        action(L"Paint: Navy",A::Paint,2),action(L"Paint: Silver",A::Paint,3),
        action(L"Toggle roof light bar",A::LightBar),action(L"Toggle ALPR and lidar",A::Equipment,0),
        action(L"Change patrol wheels",A::CycleWheels),action(L"Use this car's wheels for new units",A::SaveWheels)};
    if(menu==Page::Workshop) return workshop;
    if(menu==Page::Fleet || menu==Page::Armory || menu==Page::Locker) {
        static std::vector<Choice> catalog;
        static Page loaded=Page::Radio;
        if(loaded!=menu) {
            loaded=menu; catalog.clear();
            const auto& entries=menu==Page::Fleet?patrol::vehicles():menu==Page::Armory?patrol::weapons():patrol::uniforms();
            for(const auto& e:entries) catalog.push_back(action(e.label.c_str(),menu==Page::Fleet?A::Spawn:menu==Page::Armory?A::Issue:A::Wear,e.key));
            if(catalog.empty()) catalog.push_back({L"No verified items",{},"",Tool::Empty});
        }
        return catalog;
    }

    static const std::vector<Choice> tools{
        {L"Show XYZ",{},"",Tool::Show},{L"Show XYZH",{},"",Tool::ShowH},
        {L"Copy current XYZ",{},"",Tool::Copy},{L"Copy current XYZH",{},"",Tool::CopyH},
        {L"TP to waypoint",{},"",Tool::Waypoint},{L"TP to coords",{},"",Tool::Coordinates},
        {L"Log my XYZ",{},"",Tool::Log}};
    static const std::vector<Choice> entry{
        {L"Teleport",{},"",Tool::Submit},{L"Paste XYZ",{},"",Tool::Paste},{L"Type with D-pad",{},"",Tool::Dial}};
    static const std::vector<Choice> dial{{L"",{},"",Tool::Character}};
    if(menu==Page::Dial) return dial;
    if(menu==Page::Tools) return tools;
    if(menu==Page::Coordinates) return entry;
    static const Choice station{L"Teleport to Station",{},"",Tool::Station};
    static const Choice endShift{L"Go off duty",State::Off,"OFF DUTY"};
    static const std::vector<Choice> off{{L"Go on duty",State::Available,"ON DUTY / available"},notes,station,hotkeys};
    static const std::vector<Choice> ready{{L"Request dispatch",State::Offer,"offered"},
        {L"Set busy",State::Busy,"BUSY"},link(L"Dispatch board",Page::Board),stopLink,patrolLink,units,mdtLink,notes,station,endShift};
    static const std::vector<Choice> busy{{L"Set available",State::Available,"AVAILABLE"},stopLink,patrolLink,units,mdtLink,notes,station,endShift};
    static const std::vector<Choice> offer{{L"Accept call",State::EnRoute,"accepted"},
        {L"Decline call",State::Available,"declined / available"},patrolLink,station,endShift};
    static const Choice waypoint{L"Set call waypoint again",State::EnRoute};
    static const Choice disposition{L"File call outcome",{},"",Tool::Disposition};
    static const std::vector<Choice> route{waypoint,patrolLink,station,endShift};
    static const std::vector<Choice> priorityRoute{waypoint,patrolLink,units,
        {L"Request relief and stand down",{},"",Tool::StandDown},station,endShift};
    static const std::vector<Choice> finishedRoute{disposition,patrolLink,units,
        {L"Request relief and stand down",{},"",Tool::StandDown},station,endShift};
    static const std::vector<Choice> scene{{L"Radio report",State::Reported,"scene report transmitted"},patrolLink,station,endShift};
    static const std::vector<Choice> reported{{L"Clear scene",State::Available,"cleared / available"},patrolLink,station,endShift};
    switch(state) {
        case State::Available: return ready;
        case State::Busy: return busy;
        case State::Offer: return offer;
        case State::EnRoute:
            if(stop().incident==Incident::Report) return route;
            return readIncident(stop().id).finished?finishedRoute:priorityRoute;
        case State::Scene:
            if(stop().incident!=Incident::Report) {
                static std::vector<Choice> response{{L"Check suspect status",{},"",Tool::Disposition},patrolLink,units,{L"Request relief and stand down",{},"",Tool::StandDown},station,endShift};
                response.front().label=readIncident(stop().id).finished?disposition.label:
                    stop().incident==Incident::Medical?L"Check patient status":L"Check suspect status";
                return response;
            }
            if(std::string_view(stop().id)=="KL-TOW") {
                static const std::vector<Choice> tow{{L"Inspect marked vehicle",{},"",Tool::InspectVehicle},
                    {L"Request tow from driver report",{},"",Tool::DriverReport},patrolLink,station,endShift};
                return tow;
            }
            if(stop().interview && !interviewed) {
                static std::vector<Choice> interview{{L"",{},"",Tool::Interview},patrolLink,station,endShift};
                interview.front().label=stop().interview;
                return interview;
            }
            if(stop().followUp) {
                static std::vector<Choice> branches;
                static const TownCall* built=nullptr;
                if(built!=&stop()) {
                    built=&stop();
                    branches={{built->radioAction,{},"",Tool::FollowLead},{built->localAction,{},"",Tool::FileLocally},patrolLink,station,endShift};
                }
                return branches;
            }
            return scene;
        case State::Reported: {
            static const std::vector<Choice> retry{{L"Retry clearing waypoint",State::Available,"cleared / available"},
                {L"Close report (GPS unconfirmed)",{},"",Tool::FileOffline},patrolLink,station,endShift};
            return clearFailed?retry:reported;
        }
        default: return off;
    }
}
static State state=State::Off;
static gps::Result gpsStatus=gps::Result::Idle;
static bool moving;
static Tool shown=Tool::None;
static std::wstring coordText,liveXYZ;
static ULONGLONG nextXYZ;
static const wchar_t* title() {
    if(menu==Page::Hotkeys) return L"HOTKEYS";
    if(menu==Page::Custody) return L"CUSTODY AND TRANSPORT";
    if(menu==Page::StationServices) return L"STATION SERVICES";
    if(menu==Page::Occupants) return L"OCCUPANTS AND SEARCHES";
    if(menu==Page::Requests) return L"ASSISTANCE";
    if(menu==Page::Dialogue) return conversationMenu::heading();
    if(menu==Page::Transmissions) return L"RADIO TRAFFIC";
    if(menu==Page::Traffic) return L"TRAFFIC STOP";
    if(menu==Page::MDT) return terminal::heading.c_str();
    if(menu==Page::Notebook) return L"SHIFT NOTEBOOK";
    if(menu==Page::Board) return L"DISPATCH BOARD";
    if(menu>=Page::Patrol) {
        constexpr const wchar_t* names[]{L"POLICE SERVICES",L"MOTOR POOL",L"ARMORY",L"LOCKER",L"VEHICLE WORKSHOP"};
        return names[int(menu)-int(Page::Patrol)];
    }
    if(menu==Page::Tools) return L"TOOLS";
    if(menu==Page::Coordinates || menu==Page::Dial) return L"TP TO COORDS";
    switch(state) {
        case State::Available: return L"AVAILABLE";
        case State::Busy: return L"BUSY";
        case State::Offer: return L"CALL OFFER";
        case State::EnRoute: return L"EN ROUTE";
        case State::Scene: return L"ON SCENE";
        case State::Reported: return L"REPORT FILED";
        default: return L"OFF DUTY";
    }
}
static std::wstring positionNote;
static const wchar_t* detail() {
    if(menu==Page::Hotkeys && positionNote.empty()) return L"Choose a control to rebind. F2 binds the highlighted action on any menu.";
    if(menu==Page::Dialogue && (patrol::conversation().subject.valid() || positionNote.empty())) return conversationMenu::detail();
    if(!positionNote.empty()) return positionNote.c_str();
    if(menu==Page::Custody) return L"Manage the detained person.";
    if(menu==Page::StationServices) return L"Choose a station facility.";
    if(menu==Page::Occupants) return L"Approach the stopped vehicle.";
    if(menu==Page::Requests) return L"Select a service for your scene.";
    if(menu==Page::Transmissions) return L"Select a transmission to read it in full.";
    if(menu==Page::MDT) return terminal::detail();
    if(menu==Page::Traffic) return L"Follow the vehicle to a stop, then approach the window.";
    if(menu==Page::Board) return L"Choose a call to hear the briefing. Accept or decline on the radio.";
    if(menu==Page::Notebook) return L"Select a cleared call to read its disposition.";
    if(menu==Page::Patrol) return L"Face a civilian on foot for a stop. Cuff from arm's reach.";
    if(menu==Page::Fleet) return L"Highlight a vehicle and confirm to collect it on the pad.";
    if(menu>=Page::Fleet) return L"Use this service at its configured station location.";
    if(menu==Page::Dial) return L"Up/down picks a character. Right enters it. Left returns.";
    if(menu==Page::Coordinates) return L"Type X, Y, Z or paste a copied position.";
    if(menu==Page::Tools) return L"Position and travel";
    switch(state) {
        case State::Available: return L"Key Lento patrol. Dispatch is standing by.";
        case State::Busy: return L"Dispatch is holding calls.";
        case State::Offer: return gpsStatus==gps::Result::Idle ? dispatch().active().report : gps::description(gpsStatus);
        case State::EnRoute:
            if(stop().incident!=Incident::Report && (gpsStatus==gps::Result::Idle || gpsStatus==gps::Result::Set))
                return patrol::incidentStatus(stop().id).detail;
            return gpsStatus==gps::Result::Idle ? stop().approach : gps::description(gpsStatus);
        case State::Scene: if(stop().incident!=Incident::Report) {
                const auto status=patrol::incidentStatus(stop().id);
                static std::wstring brief;
                brief=status.detail;
                if(stop().incident!=Incident::Medical && status.started && !status.finished) brief+=L"  "+std::to_wstring(status.detained)+L" detained / "+
                    std::to_wstring(status.outstanding)+L" outstanding.";
                if(status.nearestMetres>=0) brief+=L"  Nearest marker: "+std::to_wstring(status.nearestMetres)+L" m.";
                return brief.c_str();
            }
            return stop().interview && !interviewed
            ? L"Approach the reporting party and take a statement. Dispatch can relay it if the contact is unavailable."
            : stop().finding;
        case State::Reported: return gpsStatus==gps::Result::Idle ? filedOutcome : gps::description(gpsStatus);
        default: return L"Start a patrol shift.";
    }
}

enum Control { Toggle, Up, Down, Select, Back, Phone, PhoneBack, Freeze, Cuff, ToolsToggle, FleetPickup,
    QuickFreeze, QuickCuff, QuickDrag, QuickSeat, QuickMDT, QuickStop, FieldAction, MarkTowKey, Count };
static constexpr const wchar_t* controlNames[]{L"Toggle",L"Up",L"Down",L"Select",L"Back",L"PhoneOpen",L"PhoneBack",L"Freeze",L"Cuff",L"ToolsToggle",L"FleetPickup",
    L"QuickFreeze",L"QuickCuff",L"QuickDrag",L"QuickSeat",L"QuickMDT",L"QuickStop",L"FieldAction",L"MarkTow"};
static constexpr const wchar_t* controlLabels[]{L"Open radio",L"Browse up",L"Browse down",L"Select",L"Back",L"Phone open",L"Phone back",L"Context left",L"Context right",L"Coordinate tools",L"Motor pool pickup",
    L"Freeze",L"Cuff",L"Drag",L"Seat",L"Mobile data terminal",L"Pull over",L"Suggested action",L"Mark empty car for tow"};
static_assert(std::size(controlNames)==Count && std::size(controlLabels)==Count);
static std::array<UINT,Count> keys,chords;
static std::array<bool,Count> held;
static std::array<bool,256> captured;
static UINT selectAlt,selectMouse;
static std::deque<Control> keyEvents;
static constexpr UINT inputReady=WM_APP+7;
static HHOOK keyboardHook,mouseHook;
static std::wstring directory,notice;
static std::wstring settingsPath;
static HWND panel;
static size_t selected;
static bool opened,logFailed,wasFocused,phoneRequested;
static bool nearPickup;
static std::wstring pickupHint,freezeKey,cuffKey;
static unsigned targetMask;
static patrol::FieldHint displayedField;
struct ContextButton { patrol::Action action; const wchar_t* label; };
static ContextButton contextButton(unsigned mask,bool primary) {
    using namespace patrol;
    if(primary) {
        if(mask&BookPrompt) return {Action::Book,L"Book at jail intake"};
        if(mask&StopEscortPrompt) return {Action::Drag,L"Stop escort"};
        if(mask&EscortPrompt) return {Action::Drag,L"Escort subject"};
        if((mask&SearchPrompt) && (mask&CuffPrompt)) return {Action::Search,L"Search subject"};
        if(mask&FreezePrompt) return {Action::Freeze,L"Order to freeze"};
    } else {
        if(mask&RearLeftPrompt) return {Action::Seat,L"Seat in rear left"};
        if(mask&RearRightPrompt) return {Action::Seat,L"Seat in rear right"};
        if(mask&FrontPrompt) return {Action::Seat,L"Seat in front passenger seat"};
        if(mask&CuffPrompt) return {Action::Cuff,L"Cuff subject"};
        if(mask&SearchPrompt) return {Action::Search,L"Search subject"};
    }
    return {Action::Release,nullptr};
}
static ULONGLONG noticeUntil;

// The v1 menu_share Page in LARP 33974a0. LARP owns the mapping for process lifetime.
struct MenuPage { LONG magic,version,buttons,open,heartbeat; };
static MenuPage* page;
static bool ownsHold;
static bool pickupAvailable() { return nearPickup && !opened && !ownsHold && !phoneRequested; }
static MenuPage* findPage() {
    auto p=reinterpret_cast<MenuPage*>(0x5A524F580000ull);
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(p,&info,sizeof(info)) || info.AllocationBase!=p ||
        info.State!=MEM_COMMIT || info.Protect!=PAGE_READWRITE || info.RegionSize<sizeof(*p)) {
        static MenuPage fallbackPage{0x5A524F58, 1, 0, 0, 0};
        return &fallbackPage;
    }
    if (InterlockedCompareExchange(&p->magic,0,0)!=0x5A524F58 ||
        InterlockedCompareExchange(&p->version,0,0)!=1) {
        static MenuPage fallbackPage{0x5A524F58, 1, 0, 0, 0};
        return &fallbackPage;
    }
    return p;
}
static void releaseHold() {
    if (ownsHold) InterlockedExchange(&page->open,0);
    ownsHold=false;
}
static void record(const char* event) {
    FILE* file = nullptr;
    if (_wfopen_s(&file,(directory + L"Florinida FR.log").c_str(),L"a") || !file) {
        logFailed = true;
        return;
    }
    SYSTEMTIME t;
    GetSystemTime(&t);
    int written = fprintf(file,"%04u-%02u-%02uT%02u:%02u:%02uZ  %s\n",
        t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond,event);
    logFailed = fclose(file) != 0 || written < 0;
}

static bool gameFocused(HWND w=GetForegroundWindow()) {
    DWORD pid=0;

    GetWindowThreadProcessId(w,&pid);
    return w && w!=panel && pid==GetCurrentProcessId() && !IsIconic(w);
}
static std::wstring formatXYZ(gps::Position p,std::optional<float> h={}) {
    wchar_t value[100];
    if(h) swprintf_s(value,L"%.3f, %.3f, %.3f, %.6f",p.x,p.y,p.z,*h);
    else swprintf_s(value,L"%.3f, %.3f, %.3f",p.x,p.y,p.z);
    return value;
}
static bool parseXYZ(const std::wstring& text,gps::Position& out) {
    const wchar_t* start=text.c_str();
    float values[3]{};
    for(int i=0;i<3;++i) {
        wchar_t* end=nullptr;
        values[i]=wcstof(start,&end);
        if(end==start) return false;
        start=end;
        while(iswspace(*start)) ++start;
        if(i<2) {
            if(*start==L',') ++start;
            else if(start==end) return false;
        }
    }
    out={values[0],values[1],values[2]};
    return !*start && gps::validDestination(out);
}
static bool copyXYZ(const std::wstring& text) {
    const size_t bytes=(text.size()+1)*sizeof(wchar_t);
    HGLOBAL mem=GlobalAlloc(GMEM_MOVEABLE,bytes);
    if(!mem) return false;
    void* ptr=GlobalLock(mem);
    if(!ptr) { GlobalFree(mem); return false; }
    std::memcpy(ptr,text.c_str(),bytes);
    GlobalUnlock(mem);
    bool ok=false;
    if(OpenClipboard(panel)) {
        ok=EmptyClipboard() && SetClipboardData(CF_UNICODETEXT,mem)!=nullptr;
        CloseClipboard();
    }
    if(!ok) GlobalFree(mem);
    return ok;
}
static void pasteXYZ() {
    positionNote=L"Clipboard needs three numbers: X, Y, Z.";
    if(!OpenClipboard(panel)) { positionNote=L"Clipboard busy. Try again."; return; }
    HANDLE mem=GetClipboardData(CF_UNICODETEXT);
    if(mem) {
        auto p=static_cast<const wchar_t*>(GlobalLock(mem));
        if(p) {
            size_t length=wcsnlen_s(p,(std::min)(size_t(129),GlobalSize(mem)/sizeof(wchar_t)));
            gps::Position value{};
            if(length && length<129 && length<GlobalSize(mem)/sizeof(wchar_t) &&
               parseXYZ(std::wstring(p,length),value)) {
                coordText.assign(p,length);
                positionNote.clear();
            }
            GlobalUnlock(mem);
        }
    }
    CloseClipboard();
}
static bool pasteRequested;
static std::array<bool,256> typingHeld;
static void activateShortcut();
#include "radio-hotkeys.inc"
static bool editKey(UINT vk,bool down) {
    if(vk>=typingHeld.size()) return false;
    if(!down && typingHeld[vk]) { typingHeld[vk]=false; return true; }
    if(down && typingHeld[vk]) return true;
    if(gameFocused() && handleBindingInput(vk,down)) {
        if(down && vk!=VK_MENU && vk!=VK_LMENU && vk!=VK_RMENU) typingHeld[vk]=true;
        return true;
    }
    if(down && vk!=keys[QuickMDT] && opened && menu==Page::MDT && gameFocused() && terminal::key(vk)) {typingHeld[vk]=true;return true;}
    if(!down || !opened || menu!=Page::Coordinates || !gameFocused() || moving) return false;
    wchar_t c=0;
    if(vk>='0' && vk<='9') c=static_cast<wchar_t>(vk);
    else if(vk>=VK_NUMPAD0 && vk<=VK_NUMPAD9) c=static_cast<wchar_t>(L'0'+vk-VK_NUMPAD0);
    else if(vk==VK_OEM_MINUS || vk==VK_SUBTRACT) c=L'-';
    else if(vk==VK_OEM_PERIOD || vk==VK_DECIMAL) c=L'.';
    else if(vk==VK_OEM_COMMA || vk==VK_SEPARATOR) c=L',';
    else if(vk==VK_SPACE) c=L' ';
    else if(vk=='V' && (GetAsyncKeyState(VK_CONTROL)&0x8000)) pasteRequested=true;
    else if(vk==VK_BACK) { if(!coordText.empty()) coordText.pop_back(); }
    else return false;
    if(c && coordText.size()<128) coordText+=c;
    typingHeld[vk]=true;
    positionNote.clear();
    
    return true;
}
static bool isRadioKey(UINT vk) {
    if (vk && (vk==selectAlt || vk==selectMouse)) return true;
    for (auto key: keys) if (key==vk) return true;
    return false;
}
static bool patrolShortcutsEnabled() {
    return state!=State::Off && !phoneRequested &&
        (opened ? menu==Page::Radio || menu==Page::Patrol || menu==Page::Traffic ||
                  menu==Page::Custody || menu==Page::Occupants : !ownsHold);
}
// Only consume configured buttons while the game is foreground and the menu is open.
// Keep the matching key-up paired with a swallowed key-down when the menu closes.
static bool capture(UINT vk,bool down) {
    if (vk>=captured.size() || !isRadioKey(vk)) return false;
    if (down && !opened && !ownsHold && !captured[vk] && gameFocused()) {
        if (vk==keys[Phone]) phoneRequested=true;
        else if (vk==keys[PhoneBack]) phoneRequested=false;
    }
    bool firstDown=down && !(GetAsyncKeyState((int)vk)&0x8000);
    bool menuKey=(vk==keys[ToolsToggle] || vk==keys[Toggle]) && gameFocused();
    std::optional<Control> shortcut;
    if(opened && menu==Page::MDT && vk==keys[QuickMDT] && gameFocused()) shortcut=QuickMDT;
    if(patrolShortcutsEnabled() && gameFocused()) {
        if(!opened && displayedField.label) {
            const auto control=displayedField.action==patrol::Action::MarkTowVehicle?MarkTowKey:FieldAction;
            if(vk==keys[control])shortcut=control;
        }
        for(Control c:{Freeze,Cuff,QuickFreeze,QuickCuff,QuickDrag,QuickSeat,QuickMDT,QuickStop})
            if(vk==keys[c]) {shortcut=c;break;}
    }
    bool pickupKey=vk==keys[FleetPickup] && pickupAvailable() && state!=State::Off && gameFocused();
    bool consumed=captured[vk] || (firstDown && ((opened && gameFocused()) || shortcut || menuKey || pickupKey));
    if(consumed && down && !captured[vk]) {
        std::optional<Control> event;
        if(menuKey) event=vk==keys[Toggle]?Toggle:ToolsToggle;
        else if(pickupKey) event=FleetPickup;
        else if(shortcut) event=shortcut;
        else if(vk==keys[Select] || vk==selectAlt || vk==selectMouse) event=Select;
        else for(Control c:{Up,Down,Back}) if(vk==keys[c]) {event=c;break;}
        if(event) {
            keyEvents.push_back(*event);
            if(panel) PostMessageW(panel,inputReady,0,0);
        }
    }
    captured[vk]=consumed && down;
    return consumed;
}
static LRESULT CALLBACK keyInput(int code,WPARAM msg,LPARAM data) {
    if (code==HC_ACTION) {
        auto k=reinterpret_cast<const KBDLLHOOKSTRUCT*>(data);
        bool down=msg==WM_KEYDOWN || msg==WM_SYSKEYDOWN;
        if (editKey(k->vkCode,down) || capture(k->vkCode,down)) return 1;
    }
    return CallNextHookEx(nullptr,code,msg,data);
}
static LRESULT CALLBACK mouseInput(int code,WPARAM msg,LPARAM data) {
    if (code==HC_ACTION) {
        UINT vk=0;
        switch(msg) {
            case WM_LBUTTONDOWN: case WM_LBUTTONUP: vk=VK_LBUTTON; break;
            case WM_RBUTTONDOWN: case WM_RBUTTONUP: vk=VK_RBUTTON; break;
            case WM_MBUTTONDOWN: case WM_MBUTTONUP: vk=VK_MBUTTON; break;
            case WM_XBUTTONDOWN: case WM_XBUTTONUP:
                vk=HIWORD(reinterpret_cast<const MSLLHOOKSTRUCT*>(data)->mouseData)==XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
                break;
        }
        bool down=msg==WM_LBUTTONDOWN || msg==WM_RBUTTONDOWN || msg==WM_MBUTTONDOWN || msg==WM_XBUTTONDOWN;
        if (vk && capture(vk,down)) return 1;
    }
    return CallNextHookEx(nullptr,code,msg,data);
}
static void inform(const wchar_t* message) {
    notice=message;

    noticeUntil=GetTickCount64()+2200;
    
}
static void closeRadio() {
    clearBindingInput();
    if(menu==Page::Dialogue) {conversationMenu::leave();radioAudio.silence();}
    terminal::cancelLicenseRequest();
    positionNote.clear();
    opened=false;
    if(menu!=Page::Radio) selected=0;
    menu=Page::Radio;
    pasteRequested=false;
    noticeUntil=0;

}
static void toggle(Page target) {
    bool inTools=menu==Page::Tools || menu==Page::Dial || menu==Page::Coordinates;
    if (opened && inTools==(target==Page::Tools)) { closeRadio(); return; }
    if (phoneRequested) { inform(L"Put the phone away before opening the menu."); return; }
    if (!page) { inform(L"Menu waiting for LARP trainer input (LARP_TRAINER=1)."); return; }
    if (!ownsHold && InterlockedCompareExchange(&page->open,1,0)!=0) {
        inform(L"Close the other trainer menu first."); return;
    }
    ownsHold=true;
    if(menu==Page::Dialogue && target!=menu) {conversationMenu::leave();radioAudio.silence();}
    InterlockedIncrement(&page->heartbeat);
    if(menu!=target) selected=0;
    menu=target;
    positionNote.clear();
    pasteRequested=false;

    opened=true;
    noticeUntil=0;
    
}
static void changePage(Page next) {
    clearBindingInput();
    if(next==Page::Hotkeys) hotkeysOrigin=menu;
    if(menu==Page::Dialogue && next!=menu) {conversationMenu::leave();radioAudio.silence();}
    if(next==Page::Requests && menu!=Page::Transmissions) requestsOrigin=menu;
    if(next==Page::Transmissions) refreshTransmissions();
    if(next==Page::Dialogue) dialogueOrigin=menu;
    terminal::cancelLicenseRequest();
    if(next==Page::Notebook) refreshNotebook();
    if(next==Page::Board) refreshBoard();
    if(next==Page::MDT) terminal::open();
    menu=next;
    selected=0;
    positionNote.clear();

}
#include "mdt-menu.inc"
static void travel(gps::Action action,gps::Position p={}) {
    gpsStatus=gps::request(GetForegroundWindow(),{p.x,p.y},action,p.z);
    moving=gpsStatus==gps::Result::Waiting;
    positionNote=moving?L"Teleporting...":gps::description(gpsStatus);
    if(!moving) gpsStatus=gps::Result::Idle;
}
static void scheduleOffer(ULONGLONG now) {
    nextOffer=offerSeconds?now+1000ull*offerSeconds:0;
}
static void offerCall(bool automatic,std::optional<size_t> requested={}) {
    if(patrol::trafficPursuit()) {if(!automatic) positionNote=L"Finish the traffic pursuit before requesting dispatch.";return;}
    if(requested) {
        if(!dispatch().choose(*requested)) {changePage(Page::Board);return;}
    } else dispatch().offer();
    const auto& call=dispatch().active();
    spawnLogged=false;
    changePage(Page::Radio);
    followUpStop=nullptr;
    interviewed=false;
    filedOutcome=nullptr;
    gpsStatus=gps::Result::Idle;
    state=State::Offer;
    const auto briefing=subjectOf(call)+L". "+call.location+L". "+call.report;
    logTransmission(briefing);
    radioAudio.offer(briefing);
    selected=0;
    nextOffer=0;
    assignedWaypoint.reset();
    record((std::string(call.id)+(automatic?" / Key Lento / incoming dispatch":" / Key Lento / offered")).c_str());
    if(automatic) {
        notice=std::wstring(L"Dispatch | ")+call.report;
        noticeUntil=GetTickCount64()+9000;
    }
}
static void checkIncoming(ULONGLONG now,bool inWorld) {
    if(state==State::Available && nextOffer && now>=nextOffer && inWorld &&
       !opened && !ownsHold && !phoneRequested && !patrol::trafficStopActive() && gpsStatus!=gps::Result::Waiting)
        offerCall(true);
}
static void closeReport(bool gpsCleared) {
    const auto& call=dispatch().active();
    ++shiftCleared;
    notebook.push_front({subjectOf(call),filedOutcome});
    if(notebook.size()>8) notebook.pop_back();
    refreshNotebook();
    record((std::string(call.id)+" / "+stop().id+(gpsCleared?" / cleared / GPS cleared":" / filed / GPS cleanup unconfirmed")).c_str());
    state=State::Available;
    selected=0;
    positionNote=gpsCleared?L"Scene cleared. Report added to the shift notebook.":L"Report filed. Check the remaining waypoint on the map.";
    followUpStop=nullptr;
    assignedWaypoint.reset();
    scheduleOffer(GetTickCount64());
    gpsStatus=gps::Result::Idle;
    clearFailed=false;
}
static void completeDispatchGps(gps::Result result,float z=0) {
    gpsStatus=result;
    if(clearingBookedCall) {
        clearingBookedCall=false;
        closeReport(result==gps::Result::Cleared);
        return;
    }
    if(clearingArrivalRoute) {
        clearingArrivalRoute=false;
        if(result==gps::Result::Cleared) assignedWaypoint.reset();
        record(result==gps::Result::Cleared?"Arrival / dispatch route released":"Arrival / dispatch route cleanup unconfirmed");
        gpsStatus=gps::Result::Idle;
        return;
    }
    if(endingShift) {
        endingShift=false;
        assignedWaypoint.reset();
        const bool cleared=result==gps::Result::Cleared;
        record(cleared?"OFF DUTY / call GPS released":"OFF DUTY / call GPS cleanup unconfirmed");
        positionNote=cleared?L"Shift ended. Dispatch route released.":L"Shift ended. Check the remaining waypoint on the map.";
        gpsStatus=gps::Result::Idle;
        return;
    }
    const auto& call=dispatch().active();
    if(result==gps::Result::Cleared && state==State::Reported) {
        closeReport(true);
    } else if(result==gps::Result::Set && state==State::EnRoute) {
        assignedWaypoint=stop().destination;
        char event[180];
        sprintf_s(event,"%s / GPS XY confirmed (%.2f, %.2f), sampled ground %.2f",stop().id,stop().destination.x,stop().destination.y,z);
        record(event);
        gpsStatus=gps::Result::Idle;
    } else {
        if(state==State::Reported) clearFailed=true;
        char event[180];
        sprintf_s(event,"%s / GPS request / %ls",call.id,gps::description(result));
        record(event);
    }
}
static void route(gps::Action action) {
    if(action==gps::Action::Place) routeDistance.clear();
    const auto target=action==gps::Action::ClearIfAt?assignedWaypoint.value():stop().destination;
    gpsStatus=gps::request(GetForegroundWindow(),target,action);
    if(gpsStatus!=gps::Result::Waiting) completeDispatchGps(gpsStatus);
}
static void fileReport(const wchar_t* outcome) {
    clearFailed=false;
    filedOutcome=outcome;
    state=State::Reported;
    selected=0;
    char event[320];
    sprintf_s(event,"%s / %ls",stop().id,outcome);
    record(event);
}
static void enterScene(bool automatic) {
    state=State::Scene;
    if(menu==Page::Radio) { selected=0; positionNote.clear(); }
    record((std::string(stop().id)+(automatic?" / arrival confirmed on approach":" / arrival confirmed by player")).c_str());
    if(assignedWaypoint) {
        clearingArrivalRoute=true;
        route(gps::Action::ClearIfAt);
    }
}
using PositionReader=bool (*)(gps::Position&,std::optional<float>*);
// A pursuit can leave the original dispatch point before the officer reaches it.
static float arrivalDistance(gps::Position here,const patrol::IncidentStatus& status) {
    if(stop().incident==Incident::Pursuit && status.started && status.nearestMetres>=0)
        return static_cast<float>(status.nearestMetres);
    return std::hypot(here.x-stop().destination.x,here.y-stop().destination.y);
}
static bool checkArrival(gps::Position here,const patrol::IncidentStatus& status) {
    if(state!=State::EnRoute || !status.started || status.finished || gpsStatus==gps::Result::Waiting) return false;
    const auto origin=std::hypot(here.x-stop().destination.x,here.y-stop().destination.y);
    if(!(origin<=40.f || arrivalDistance(here,status)<=40.f)) return false;
    enterScene(true);
    return true;
}
static bool atScene(PositionReader readPosition,const patrol::IncidentStatus& status={}) {
    gps::Position here{};
    if(!readPosition(here,nullptr)) { positionNote=L"Waiting for a player position. Retry in free roam."; return false; }
    const float metres=arrivalDistance(here,status);
    if(std::isfinite(metres) && metres<=40.f) return true;
    wchar_t message[120];
    const auto target=stop().incident==Incident::Pursuit && status.nearestMetres>=0?L"last sighting":L"scene";
    swprintf_s(message,L"%.0f m to the %ls. Approach within 40 m.",metres,target);
    positionNote=message;
    return false;
}
static void activate(PositionReader readPosition=gps::playerPosition,IncidentReader readIncident=patrol::incidentStatus) {
    if(gpsStatus==gps::Result::Waiting) return;
    const auto& available=choices(state,readIncident);
    if(available.empty() || selected>=available.size()) {selected=0;return;}
    const auto item=available[selected];
    positionNote.clear();
    switch(item.tool) {
        case Tool::ReadTransmission: if(item.arg>=0) positionNote=trafficSnapshot.at(item.arg);return;
        case Tool::DialogueChoice:
            selected=0;
            if(!conversationMenu::select(item.key)) changePage(dialogueOrigin);
            return;
        case Tool::Terminal: terminal::choose(); return;
        case Tool::EditBinding: startControlEdit(item.arg); return;
        case Tool::Disposition: {
            const auto reading=readIncident(stop().id);
            if(reading.finished) fileReport(reading.detail);
            return;
        }
        case Tool::StandDown: fileReport(L"Relief requested. Unit stood down."); return;
        case Tool::FileOffline: closeReport(false); return;
        case Tool::ReadEntry:
            positionNote=item.arg<0?L"Clear a scene to add the first report.":notebook.at(item.arg).outcome;
            return;
        case Tool::InspectVehicle: {
            if(!atScene(readPosition)) return;
            const auto car=patrol::roadsideVehicle();
            if(!car) {positionNote=L"No parked vehicle identified. Take the driver's report or check the forecourt again.";return;}
            if(!car->onFoot || car->metres>5.f) {
                wchar_t hint[100];
                swprintf_s(hint,L"Vehicle %.0f m away. Stand within 5 m on foot to inspect.",car->metres);
                positionNote=hint;
                return;
            }
            fileReport(L"Officer checked the parked vehicle and confirmed the pickup location for the tow desk.");
            return;
        }
        case Tool::DriverReport:
            if(atScene(readPosition)) fileReport(L"Dispatch sent the driver's reported location to the tow desk. Vehicle inspection pending.");
            return;
        case Tool::PreviewCall: offerCall(false,size_t(item.arg)); return;
        case Tool::Interview: {
            if(!atScene(readPosition)) return;
            const auto metres=patrol::witnessDistance(stop().id);
            if(metres && *metres>6.f) {
                wchar_t hint[100];
                swprintf_s(hint,L"Reporting party %.0f m away. Move within 6 m to speak.",*metres);
                positionNote=hint;
                return;
            }
            interviewed=true;
            selected=0;
            if(!metres) positionNote=std::wstring(L"Dispatch callback: ")+stop().finding;
            record((std::string(stop().id)+(metres?" / witness interviewed":" / statement relayed by dispatch")).c_str());
            return;
        }
        case Tool::FileLocally: fileReport(stop().localOutcome); return;
        case Tool::FollowLead:
            followUpStop=stop().followUp;
            interviewed=false;
            state=State::EnRoute;
            selected=0;
            record((std::string(followUpStop->id)+" / follow-up assigned").c_str());
            route(gps::Action::Place);
            return;
        case Tool::Navigate:
            changePage(Page(item.arg));
            if(menu==Page::Dialogue) conversationMenu::open(dialogueOrigin==Page::Traffic);
            return;
        case Tool::PatrolAction:
            if(patrol::Action(item.arg)==patrol::Action::AskID) {
                terminal::requestLicense();
                return;
            }
            if(patrol::Action(item.arg)==patrol::Action::Book || patrol::Action(item.arg)==patrol::Action::Pickup) {
                terminal::beginBooking(patrol::Action(item.arg)); return;
            }
            if(patrol::Action(item.arg)==patrol::Action::Spawn) {
                char event[160];
                sprintf_s(event,"Motor pool / requested %ls (%016llX)",item.label,item.key);
                record(event);
                positionNote=L"Requesting vehicle...";
            }
            patrol::send(patrol::Action(item.arg),item.key); return;
        case Tool::Empty: positionNote=L"No compatible item has been identified for this category."; return;

        case Tool::Coordinates: coordText.clear(); changePage(Page::Coordinates); return;
        case Tool::Dial: dialIndex=0; changePage(Page::Dial); return;
        case Tool::Character: {
            wchar_t c=dialCharacters[dialIndex];
            if(c==L'<') { if(!coordText.empty()) coordText.pop_back(); }
            else if(coordText.size()<128) coordText+=c;
            return;
        }
        case Tool::Paste: pasteXYZ(); selected=0; return;
        case Tool::Submit: {
            gps::Position p{};
            if(parseXYZ(coordText,p)) travel(gps::Action::ToCoords,p);
            else positionNote=L"Enter three valid numbers, for example -2143, -5226, 3.5.";
            return;
        }
        case Tool::Station: {
            const auto pickup=patrol::motorPoolLocation();
            if(pickup.set) travel(gps::Action::ToCoords,pickup.p);
            else positionNote=L"Set MotorPool in Florinida FR-station.ini to use station travel.";
            return;
        }
        case Tool::Waypoint: travel(gps::Action::ToWaypoint); return;
        case Tool::Show: case Tool::ShowH: shown=shown==item.tool?Tool::None:item.tool; nextXYZ=0; return;
        default: break;
    }
    if(item.tool==Tool::Log || item.tool==Tool::Copy || item.tool==Tool::CopyH) {
        gps::Position p{};
        std::optional<float> h;
        if(gps::playerPosition(p,item.tool==Tool::CopyH?&h:nullptr)) {
            if(item.tool==Tool::Copy || item.tool==Tool::CopyH) {
                if(item.tool==Tool::CopyH && !h){positionNote=L"Heading unavailable. Use Copy current XYZ.";return;}
                auto text=formatXYZ(p,h);
                positionNote=copyXYZ(text)?L"Copied "+text:L"Clipboard busy. Try again.";
                return;
            }
            wchar_t coords[100];
            swprintf_s(coords,L"X %.2f   Y %.2f   Z %.2f",p.x,p.y,p.z);
            positionNote=coords;
            char event[160];
            bool onCall=state==State::Offer || state==State::EnRoute || state==State::Scene || state==State::Reported;
            sprintf_s(event,"%s / player XYZ (%.2f, %.2f, %.2f)",onCall?dispatch().active().id:"Patrol",p.x,p.y,p.z);
            record(event);
        } else positionNote=L"Player position unavailable. Retry in free roam.";
        
        return;
    }
    if(item.next==State::Offer) { offerCall(false); return; }
    if(state==State::Reported && item.next==State::Available) { route(gps::Action::Clear); return; }
    if(item.next==State::EnRoute) {
        if(state==State::Offer) record((std::string(stop().id)+" / Key Lento / accepted").c_str());
        state=State::EnRoute;
        selected=0;
        route(gps::Action::Place);
        return;
    }
    gpsStatus=gps::Result::Idle;
    if(item.next==State::Scene) {
        auto status=readIncident(stop().id);
        if(!atScene(readPosition,status)) return;
        if(stop().incident!=Incident::Report && !status.started) {
            // Keep showing live staging progress as the script retries.
            return;
        }
        enterScene(false);
        return;
    }
    if(item.next==State::Reported) { fileReport(stop().outcome); return; }
    const bool assigned=state>=State::Offer;
    if(assigned) record((std::string(stop().id)+" / "+(item.next==State::Off?"cancelled / shift ended":item.event)).c_str());
    if(!assigned || item.next==State::Off) record(item.event);
    if(state==State::Off && item.next==State::Available) {
        shiftStarted=GetTickCount64();shiftIDs=shiftCleared=shiftIntakes=shiftPursuits=0;
        terminal::knownContacts.clear();notebook.clear();refreshNotebook();radioTraffic.clear();
    }
    if(item.next==State::Off && shiftStarted){
        lastReport=std::to_wstring((GetTickCount64()-shiftStarted)/60000)+L" min on duty | "+
            std::to_wstring(shiftCleared)+L" calls cleared | "+std::to_wstring(shiftPursuits)+L" traffic pursuits ended | "+
            std::to_wstring(shiftIDs)+L" ID checks | "+std::to_wstring(shiftIntakes)+L" prisoners booked";
        notebook.push_front({L"End-of-shift report",lastReport});refreshNotebook();
        char line[320];sprintf_s(line,"End-of-shift report / %ls",lastReport.c_str());record(line);
        positionNote=lastReport;shiftStarted=0;
    }
    endingShift=item.next==State::Off && assignedWaypoint.has_value();
    state=item.next;
    if(state==State::Off) {terminal::clearLicense();radioAudio.silence();}
    selected=0;
    if(state==State::Available) scheduleOffer(GetTickCount64()); else nextOffer=0;
    if(endingShift) route(gps::Action::ClearIfAt);
}
#include "hud-menu.inc"

static void activateShortcut() {
    auto press=std::exchange(pendingShortcut,{});
    if(!press || press->state!=state || press->fromMenu!=opened || (opened && menu!=press->page)) return;
    if(!opened) {
        if(phoneRequested || ownsHold || !isFieldPage(press->page) || (state==State::Off && press->page!=Page::Radio))return;
        if(press->page==Page::Radio) {
            const auto& available=choices(state);
            if(std::none_of(available.begin(),available.end(),[&](const Choice& row){return row.label==press->label;})) {
                inform(L"That radio action is unavailable here.");return;
            }
        }
        toggle(Page::Radio);
        if(!opened) return;
        changePage(press->page);
    }
    const auto& rows=choices(state);
    // Keep the selected instance if a menu contains two identical labels.
    if(selected>=rows.size() || rows[selected].label!=press->label) {
        auto row=std::find_if(rows.begin(),rows.end(),[&](const Choice& c){return c.label==press->label;});
        if(row==rows.end()){positionNote=L"That action is unavailable here.";return;}
        selected=static_cast<size_t>(row-rows.begin());
    }
    activate();
}

static void tick() {
    bool assigned=state==State::Offer || state==State::EnRoute || state==State::Scene || state==State::Reported;
    patrol::sync(state!=State::Off,assigned?stop().id:nullptr,assigned?stop().destination:gps::Point{},
        assigned && state!=State::Offer && (state!=State::Reported || stop().incident==Incident::Report),
        state==State::Scene || state==State::Reported);
    if(!spawnLogged && (state==State::EnRoute || state==State::Scene) && stop().incident!=Incident::Report) {
        const auto status=patrol::incidentStatus(stop().id);
        if(status.started && status.spawnMetres>=0) {
            char event[144];
            sprintf_s(event,"%s / %s placed and confirmed / officer %d m from scene",stop().id,
                stop().incident==Incident::Medical?"patient":"suspects",status.spawnMetres);
            record(event);
            spawnLogged=true;
        }
    }
    if(gpsStatus!=gps::Result::Waiting) {
        if(auto booked=patrol::takeBooking()) {
            ++shiftIntakes;
            if(state==State::Busy || state==State::Available) {
                state=State::Available; selected=0; scheduleOffer(GetTickCount64());
                record("AVAILABLE / jail intake confirmed");
            } else if(*booked && (state==State::Scene || state==State::EnRoute || state==State::Reported)) {
                const auto reading=patrol::incidentStatus(stop().id);
                if(state==State::Reported || reading.finished) {
                    if(state!=State::Reported) fileReport(reading.detail);
                    if(assignedWaypoint) {clearingBookedCall=true; route(gps::Action::ClearIfAt);}
                    else closeReport(true);
                }
            }
            inform(L"Jail intake confirmed. Charges and hearings are in the MDT.");
        }
    }
    auto reply=patrol::result();
    if(auto sample=patrol::takePursuitSample()) record(sample->c_str());
    if(auto outcome=patrol::takeTrafficOutcome()) {
        ++shiftPursuits;
        notebook.push_front({L"Traffic stop pursuit",*outcome});
        if(notebook.size()>8) notebook.pop_back();
        refreshNotebook();
        if(menu==Page::Notebook) selected=0;
        char event[320]; sprintf_s(event,"Traffic pursuit / %ls",outcome->c_str()); record(event);
        inform(outcome->c_str());
    }
    if(auto plate=patrol::takePlate()) terminal::receivePlate(*plate);
    if(auto interview=patrol::takeInterviewStatement();interview && state==State::Scene && stop().interview && *interview==stop().id) {
        interviewed=true;logTransmission(L"Reporting party statement received.");if(menu==Page::Radio) selected=0;
    }
    if(auto subject=patrol::takePresentedSubject())terminal::receiveLicense(*subject);
    if(auto speech=patrol::takeDialogueSpeech();speech && menu==Page::Dialogue && opened && gameFocused())
        radioAudio.dialogue(*speech);
    if(!reply.empty()) {
        if(state!=State::Off) logTransmission(reply);
        char event[400]; sprintf_s(event,"Police services / %ls",reply.c_str()); record(event);
        const bool liveDispatch=menu==Page::Radio && (state==State::EnRoute || state==State::Scene) && stop().incident!=Incident::Report;
        if(opened && !liveDispatch) { positionNote=reply; }
        else inform(reply.c_str());
    }
    if(gpsStatus==gps::Result::Waiting) {
        float z=0;
        gpsStatus=gps::poll(&z);
        if(gpsStatus!=gps::Result::Waiting) {
            if(moving) {
                moving=false;
                char result[150];
                sprintf_s(result,"Tools / teleport / %ls",gps::description(gpsStatus));
                record(result);
                if(opened && menu==Page::Coordinates && gpsStatus==gps::Result::Moved) changePage(Page::Tools);
                if(opened) positionNote=gps::description(gpsStatus);
                gpsStatus=gps::Result::Idle;
            } else completeDispatchGps(gpsStatus,z);
        }
    }
    HWND game=GetForegroundWindow();
    if (!gameFocused(game)) {
        patrol::allowFieldInteractions(false);
        keyEvents.clear();
        clearBindingInput(); displayedField={};
        if (wasFocused) { closeRadio(); releaseHold();radioAudio.silence(); }
        wasFocused=false;
        clearHud();
        return;
    }
    if (!page) page=findPage();
    radioAudio.tick();
    static ULONGLONG nextPickup=0;
    if(GetTickCount64()>=nextPickup) {
        nextPickup=GetTickCount64()+250;
        gps::Position p{};
        bool inWorld=gps::playerPosition(p);
        bool nearby=inWorld && patrol::atMotorPool(p);
        checkIncoming(GetTickCount64(),inWorld);
        if(state==State::EnRoute && inWorld) {
            const auto status=patrol::incidentStatus(stop().id);
            const float metres=arrivalDistance(p,status);
            wchar_t distance[64];
            const auto target=stop().incident==Incident::Pursuit && status.nearestMetres>=0?L"last sighting":L"scene";
            if(metres>=1000.f) swprintf_s(distance,L"%.1f km to %ls",metres/1000.f,target);
            else swprintf_s(distance,L"%.0f m to %ls",metres,target);
            routeDistance=distance;
            if(checkArrival(p,status) && !opened && !phoneRequested) inform(
                stop().incident==Incident::Pursuit?L"On scene. Keep the Buffalo in sight.":
                stop().incident==Incident::StoreAlarm?L"On scene. Approach the 24/7 on foot.":L"On scene. Check the radio for your assignment.");
        } else routeDistance.clear();
        if(nearPickup!=nearby) { nearPickup=nearby;  }
    }
    if(shown!=Tool::None && GetTickCount64()>=nextXYZ) {
        gps::Position p{};
        std::optional<float> h;
        bool withHeading=shown==Tool::ShowH;
        std::wstring text=L"Player position unavailable";
        if(gps::playerPosition(p,withHeading?&h:nullptr)) {
            text=(withHeading?L"XYZH   ":L"XYZ   ")+formatXYZ(p,h);
            if(withHeading) text+=h?L" rad":L"   H unavailable";
        }
        nextXYZ=GetTickCount64()+50;
        if(text!=liveXYZ) {liveXYZ=std::move(text);}
    }
    if(std::exchange(pasteRequested,false) && menu==Page::Coordinates) pasteXYZ();
    std::array<bool,Count> pressed{};
    // Convert the published GameInput button layout to the INI's XInput mask format.
    constexpr WORD masks[]{XINPUT_GAMEPAD_START,XINPUT_GAMEPAD_BACK,XINPUT_GAMEPAD_A,XINPUT_GAMEPAD_B,
        XINPUT_GAMEPAD_X,XINPUT_GAMEPAD_Y,XINPUT_GAMEPAD_DPAD_UP,XINPUT_GAMEPAD_DPAD_DOWN,
        XINPUT_GAMEPAD_DPAD_LEFT,XINPUT_GAMEPAD_DPAD_RIGHT,XINPUT_GAMEPAD_LEFT_SHOULDER,
        XINPUT_GAMEPAD_RIGHT_SHOULDER,XINPUT_GAMEPAD_LEFT_THUMB,XINPUT_GAMEPAD_RIGHT_THUMB};
       LONG raw=page ? InterlockedCompareExchange(&page->buttons,0,0) : 0;
    UINT pad=0;
    if (!raw) {
        for (DWORD i=0; i<4; ++i) {
            XINPUT_STATE xi{};
            if (XInputGetState(i, &xi) == ERROR_SUCCESS) {
                pad = xi.Gamepad.wButtons;
                break;
            }
        }
    }
    for (size_t i=0;i<std::size(masks);++i) if (raw & (1L<<i)) pad|=masks[i];
    for(size_t i=0;i<Count;++i) {
        UINT k=keys[i];
        bool latched=i==Select || i==Toggle || i==ToolsToggle || i==Freeze || i==Cuff || i>=FleetPickup ||
            (opened && (i==Up || i==Down || i==Back));
        pressed[i]=(!latched && k && (captured[k] || (GetAsyncKeyState((int)k)&0x8000))) ||
            (chords[i] && (pad & chords[i])==chords[i]);
    }
    std::optional<Control> tap;
    if(!keyEvents.empty()) {tap=keyEvents.front();keyEvents.pop_front();}
    auto edge=[&](Control c){return tap==c || (wasFocused && pressed[c] && !held[c]);};
    if (!opened && !ownsHold) {
        if (edge(Phone)) phoneRequested=true;
        else if (edge(PhoneBack)) phoneRequested=false;
    }
    static patrol::TargetPrompt displayed;
    const auto lastShown=displayed;
    const auto lastField=displayedField;
    displayedField=(!opened && !ownsHold && !phoneRequested && state!=State::Off)?patrol::fieldHint():patrol::FieldHint{};
    displayed=(!opened && !ownsHold && !phoneRequested && state!=State::Off)?patrol::targetOptions():patrol::TargetPrompt{};
    targetMask=displayed.mask;
    static UINT previousPad=0;
    UINT padEdge=wasFocused?(pad & ~previousPad):0;
    previousPad=pad;
    const auto primary=contextButton(targetMask,true),secondary=contextButton(targetMask,false);
    bool targetFreeze=primary.label && ((padEdge & XINPUT_GAMEPAD_DPAD_LEFT) || edge(Freeze));
    bool targetCuff=secondary.label && ((padEdge & XINPUT_GAMEPAD_DPAD_RIGHT) || edge(Cuff));
    bool confirm=edge(Select);
    if(editingRow || editingControl || enteringNumber) {
        // Keep publishing the handset and consuming the controller hold during input.
    } else if(pendingShortcut) activateShortcut();
    else if(edge(Toggle) || edge(ToolsToggle)) toggle(edge(Toggle)?(patrol::trafficStopActive()?Page::Traffic:Page::Radio):Page::Tools);
    else if(!opened && lastField.label && edge(lastField.action==patrol::Action::MarkTowVehicle?MarkTowKey:FieldAction)) {
        if(lastField.action==patrol::Action::AskID) {
            toggle(Page::Patrol);
            if(opened) {
                terminal::licenseRequestPage=menu;
                positionNote=L"Requesting identification.";
                patrol::sendField(lastField);
            }
        } else patrol::sendField(lastField);
    }
    else if(opened && menu==Page::MDT && edge(QuickMDT)) closeRadio();
    else if(patrolShortcutsEnabled() && edge(QuickMDT)) {
        if(!opened) toggle(Page::MDT);
        if(opened) changePage(Page::MDT);
    }
    else if(patrolShortcutsEnabled() && (edge(QuickFreeze)||edge(QuickCuff)||edge(QuickDrag)||edge(QuickSeat)||edge(QuickStop))) {
        using A=patrol::Action;
        const A act=edge(QuickFreeze)?A::Freeze:edge(QuickCuff)?A::Cuff:edge(QuickDrag)?A::Drag:edge(QuickSeat)?A::Seat:A::TrafficStop;
        if(act==A::TrafficStop && patrol::trafficStopActive()) {if(opened) changePage(Page::Traffic);else toggle(Page::Traffic);}
        else if(lastShown.mask && !opened && act!=A::TrafficStop) patrol::sendTarget(act,lastShown);
        else patrol::send(act);
    }
    else if(edge(FleetPickup) && pickupAvailable() && state!=State::Off) {selected=0;toggle(Page::Fleet);}
    else if(targetFreeze || targetCuff) {
        auto act=targetFreeze?primary.action:secondary.action;
        if(act==patrol::Action::Book) terminal::beginBooking(act,lastShown.ped);
        else patrol::sendTarget(act,lastShown);
    }
    else if(targetMask && (edge(Freeze)||edge(Cuff))) { /* Action unavailable for this target. */ }
    else if(opened && patrolShortcutsEnabled() && (edge(Freeze)||edge(Cuff)))
        patrol::send(edge(Freeze)?patrol::Action::Freeze:patrol::Action::Cuff);
    else if (opened) {
        auto count=choices(state).size();
        if(selected>=count) selected=0;
        if(edge(Up) || edge(Down)) positionNote.clear();
        if (edge(Back)) {
            if(menu==Page::Dialogue) {if(!conversationMenu::back()) changePage(dialogueOrigin);else selected=0;}
            else if(menu==Page::Requests) changePage(requestsOrigin);
            else if(menu==Page::Transmissions) changePage(Page::Requests);
            else if(menu==Page::Hotkeys) changePage(hotkeysOrigin);
            else if(menu==Page::Occupants) changePage(Page::Traffic);
            else if(menu==Page::Custody || menu==Page::StationServices) changePage(Page::Patrol);
            else if(menu==Page::MDT) {if(!terminal::back()) changePage(Page::Radio);}
            else if(menu==Page::Notebook || menu==Page::Board || menu==Page::Traffic) changePage(Page::Radio);
            else if(menu>=Page::Fleet) changePage(Page::StationServices);
            else if(menu==Page::Patrol) changePage(Page::Radio);
            else if(menu==Page::Dial) changePage(Page::Coordinates);
            else if(menu==Page::Coordinates) changePage(Page::Tools);
            else closeRadio();
        }
        else if(menu==Page::Dial && (edge(Up) || edge(Down))) {
            constexpr size_t n=std::size(dialCharacters)-1;
            dialIndex=(dialIndex+(edge(Up)?n-1:1))%n;
        }
        else if (edge(Up)) selected=(selected+count-1)%count;
        else if (edge(Down)) selected=(selected+1)%count;
        else if (confirm) activate();

    }
    if (ownsHold) {
        // Drain the closing D-pad/button press before resuming delivery to the game.
        if (opened || (raw & 0xffc)) InterlockedIncrement(&page->heartbeat);
        else releaseHold();
    }
    static ULONGLONG nextStatusPaint=0;
    patrol::allowFieldInteractions(!opened && !ownsHold && !phoneRequested && state!=State::Off &&
        page && InterlockedCompareExchange(&page->open,0,0)==0);
    const bool interactive=opened || targetMask || displayedField.label || shown!=Tool::None || pickupAvailable() || GetTickCount64()<noticeUntil;
    if (interactive) {
        nextStatusPaint=0;
        paintMenu(game);
    } else if(state!=State::Off) {
        const auto now=GetTickCount64();
        if(!hudVisible || now>=nextStatusPaint) {paintMenu(game);nextStatusPaint=now+250;}
    } else clearHud();
    held=pressed;
    wasFocused=true;
}
static UINT binding(const wchar_t* section,const wchar_t* key,UINT fallback,UINT max) {
    UINT v=GetPrivateProfileIntW(section,key,fallback,settingsPath.c_str());
    return v<=max ? v : fallback;
}
static DWORD WINAPI run(void* module) {
    wchar_t path[32768];
    DWORD n=GetModuleFileNameW((HMODULE)module,path,32768);
    if (!n || n>=32768) return 1;
    directory.assign(path,n);
    directory.resize(directory.find_last_of(L"\\/")+1);
    settingsPath=directory+L"Florinida FR.ini";
    if(GetFileAttributesW(settingsPath.c_str())==INVALID_FILE_ATTRIBUTES) settingsPath=directory+L"TKFR.ini";
    offerSeconds=binding(L"Dispatch",L"OfferIntervalSeconds",90,3600);
    terminal::hearingMinutes=(std::max)(1u,binding(L"MDT",L"HearingDelayMinutes",5,10080));
    patrol::init((HMODULE)module,directory);
    const UINT defaults[]{'T',VK_UP,VK_DOWN,VK_RIGHT,VK_LEFT,VK_UP,VK_BACK,VK_F7,VK_F8,VK_OEM_PERIOD,'E',
        VK_NUMPAD1,VK_NUMPAD2,VK_NUMPAD3,VK_NUMPAD4,VK_NUMPAD5,VK_ADD,VK_NUMPAD0,VK_NUMPAD9};
    const UINT pads[Count]{0xc0,1,2,8,4,1,0x2000,0,0,0x0180,0,
        0,0,0,0,0,0,0,XINPUT_GAMEPAD_RIGHT_SHOULDER|XINPUT_GAMEPAD_RIGHT_THUMB};
    static_assert(std::size(defaults)==Count);
    for (size_t i=0;i<Count;++i) {
        keys[i]=binding(L"Keyboard",controlNames[i],defaults[i],254);
        chords[i]=binding(L"Controller",controlNames[i],pads[i],65535);
    }
    loadRowBindings();
    refreshControlLabels();
    selectAlt=binding(L"Keyboard",L"SelectAlt",VK_RETURN,254);
    selectMouse=binding(L"Keyboard",L"SelectMouse",VK_LBUTTON,254);
    WNDCLASSW cls{};
    cls.lpfnWndProc=DefWindowProcW;
    cls.hInstance=(HMODULE)module;
    cls.lpszClassName=L"FlorinidaFR.Input";
    if (!RegisterClassW(&cls)) { record("Radio registration failed"); return 1; }
    panel=CreateWindowExW(0,cls.lpszClassName,L"",0,0,0,0,0,HWND_MESSAGE,nullptr,cls.hInstance,nullptr);
    if (!panel) { record("Radio window failed"); return 1; }
    HMODULE renderer=LoadLibraryW((directory+L"FlorinidaHud.renderer").c_str());
    StartHud start=nullptr;
    if(renderer) { auto symbol=GetProcAddress(renderer,"StartFlorinidaHudV3"); memcpy(&start,&symbol,sizeof(start)); }
    if(start) hud=start((directory+L"Florinida FR-render.log").c_str());
    if(!hud) {record("D3D12 menu renderer unavailable; menu input disabled"); return 1;}
    patrol::PortraitCapture capture=nullptr;
    auto photoExport=GetProcAddress(renderer,"FlorinidaPortrait");
    memcpy(&capture,&photoExport,sizeof(capture));patrol::configurePortrait(capture);
    const auto volume=binding(L"Audio",L"Volume",70,100);
    if(!radioAudio.start(volume,binding(L"Audio",L"DispatchChime",1,1)!=0,binding(L"Audio",L"DispatchVoice",1,1)!=0,
                         binding(L"Audio",L"DialogueVoice",1,1)!=0)) record("Windows speech unavailable / text and dispatch chime available");
    record("Florinida FR 0.1.1 / OFF DUTY / D3D12 menu");
    if (!SetTimer(panel,1,16,nullptr)) { record("Input timer failed"); return 1; }
    keyboardHook=SetWindowsHookExW(WH_KEYBOARD_LL,keyInput,(HMODULE)module,0);
    bool needsMouse=(selectAlt && selectAlt<=VK_XBUTTON2) || (selectMouse && selectMouse<=VK_XBUTTON2);
    for (UINT vk:keys) if (vk && vk<=VK_XBUTTON2) needsMouse=true;
    if (needsMouse) mouseHook=SetWindowsHookExW(WH_MOUSE_LL,mouseInput,(HMODULE)module,0);
    if (!keyboardHook || (needsMouse && !mouseHook)) {
        record("Radio disabled / could not reserve configured menu inputs");
        if(keyboardHook) UnhookWindowsHookEx(keyboardHook);
        if(mouseHook) UnhookWindowsHookEx(mouseHook);
        return 1;
    }
    MSG msg;
    while (GetMessageW(&msg,nullptr,0,0)>0) {
        if (msg.message==WM_TIMER || msg.message==inputReady) tick();
        else DispatchMessageW(&msg);
    }
    radioAudio.stop();
    return 0;
}
BOOL WINAPI DllMain(HINSTANCE module,DWORD reason,LPVOID) {
    if (reason==DLL_PROCESS_ATTACH) {
        HANDLE worker=CreateThread(nullptr,0,run,module,0,nullptr);
        if (!worker) return FALSE;
        CloseHandle(worker);
    }
    return TRUE;
}











