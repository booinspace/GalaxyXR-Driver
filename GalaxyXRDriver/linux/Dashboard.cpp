#include <openvr.h>
#include <cairo/cairo.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <libintl.h>
#include <string>
#include <thread>
#include <vector>
#include <fcntl.h>
#include <spawn.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>

extern char** environ;

namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr int kWidth = 1060, kHeight = 700;
constexpr auto kAppKey = "org.galaxyxr.companion.dashboard";
const char* t(const char* message) { return gettext(message); }

struct Rect {
    int x, y, w, h;
    bool Contains(float a, float b) const { return a >= x && a < x+w && b >= y && b < y+h; }
};
struct Field {
    const char* key;
    const char* label;
    double step=0;
    const char* unit="";
    int decimals=0;
    double scale=1;
};
constexpr Field kDriver[]{
    {"nativeIdentity", "Show Samsung Galaxy XR identity"},
    {"nativeInputProfile", "Use native Galaxy XR input profiles"},
    {"controllerBypass", "Leave Galaxy XR controller overrides off"},
    {"gameLinkLayout", "Use Game Link controller bindings"},
    {"nativeResolution", "Request a custom SteamVR render size"},
    {"renderWidth", "Render width per eye", 32, " px"},
    {"renderHeight", "Render height per eye", 32, " px"},
};
constexpr Field kImage[]{
    {"enabled", "Enable Vulkan image processing"},
    {"brightness", "Brightness", 0.05, "", 2},
    {"saturation", "Saturation", 1},
    {"vibrance", "Vibrance", 1},
    {"contrast", "Contrast", 1},
    {"contrastMidpoint", "Contrast midpoint", 1},
    {"contrastLinear", "Apply contrast in linear color space"},
    {"gamma", "Gamma", 0.01, "", 2},
    {"useSharpening", "Use Steam Link sharpening"},
    {"sharpeningStrength", "Sharpening strength (%)", 5, "%", 0, 100},
};
constexpr Field kEncoder[]{
    {"encodeWidth", "Encode width request", 32, " px"},
    {"streamFormatWidth", "Transport view width", 32, " px"},
    {"targetBandwidth", "Target bitrate", 10, " Mbit/s"},
    {"recommendedBandwidthMbit", "Recommended bandwidth", 10, " Mbit/s"},
    {"automaticBandwidth", "Automatic bitrate"},
    {"automaticStreamFormatWidth", "Automatic transport width"},
    {"10bit", "Request 10-bit encoding"},
};
struct Tab {
    const char* name;
    const Field* fields;
    size_t count;
};
constexpr Tab kTabs[]{
    {"Driver Settings", kDriver, std::size(kDriver)},
    {"Image Settings", kImage, std::size(kImage)},
    {"Encoder", kEncoder, std::size(kEncoder)},
    {"Debug", nullptr, 0},
    {"Setup", nullptr, 0},
};

bool IsSharpening(const std::string& key) { return key=="useSharpening" || key=="sharpeningStrength"; }

pid_t SteamVRServer()
{
    std::error_code error;
    for (const auto& entry : fs::directory_iterator("/proc", fs::directory_options::skip_permission_denied, error)) {
        const auto name=entry.path().filename().string();
        if (name.find_first_not_of("0123456789") != std::string::npos) continue;
        struct stat owner{};
        if (stat(entry.path().c_str(),&owner) || owner.st_uid != getuid()) continue;
        std::ifstream comm(entry.path()/"comm");
        std::string process;
        if (std::getline(comm,process) && process == "vrserver") return static_cast<pid_t>(std::stol(name));
    }
    return 0;
}

Json Companion(const fs::path& package, const char* action, const Json* changes = nullptr)
{
    const std::string executable = (package / "galaxyxr-companion").string();
    const std::string data = changes ? changes->dump() : "";
    char* args[]{const_cast<char*>(executable.c_str()), const_cast<char*>(action),
        changes ? const_cast<char*>(data.c_str()) : nullptr, nullptr};
    int pipe[2];
    if (pipe2(pipe, O_CLOEXEC) == -1) return {{"error", t("Could not open Companion settings.")}};
    posix_spawn_file_actions_t files;
    int result = posix_spawn_file_actions_init(&files);
    if (result == 0) {
        result = posix_spawn_file_actions_adddup2(&files, pipe[1], STDOUT_FILENO);
        if (result == 0) result = posix_spawn_file_actions_addclose(&files, pipe[0]);
        if (result == 0) result = posix_spawn_file_actions_addclose(&files, pipe[1]);
    } else {
        close(pipe[0]);
        close(pipe[1]);
        return {{"error", t("Could not open Companion settings.")}};
    }
    pid_t pid{};
    if (result == 0) result = posix_spawn(&pid, executable.c_str(), &files, nullptr, args, environ);
    posix_spawn_file_actions_destroy(&files);
    close(pipe[1]);
    std::string output;
    if (result == 0) {
        char buffer[4096];
        ssize_t count;
        do {
            count = read(pipe[0], buffer, sizeof(buffer));
            if (count > 0 && output.size() <= 32768) output.append(buffer, count);
        } while (count > 0 || (count == -1 && errno == EINTR));
        int status{};
        while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
    }
    close(pipe[0]);
    auto report = Json::parse(output, nullptr, false);
    if (!report.is_object()) return {{"error", t("Could not read Companion settings.")}};
    return report;
}

struct Color { double r, g, b; };
constexpr Color kBackground{.045,.067,.10}, kRow{.080,.106,.146}, kPanel{.112,.156,.196};
constexpr Color kLight{.94,.97,1.0}, kMuted{.66,.74,.81}, kAccent{.44,.91,.83}, kDark{.04,.10,.13};

class Page {
public:
    explicit Page(fs::path package) : package_(std::move(package)) {}
    ~Page() { cairo_destroy(cr_); cairo_surface_destroy(surface_); }

    bool Refresh()
    {
        const auto data = Companion(package_, tab_ == 3 ? "--dashboard-debug" : "--dashboard-status");
        if (data == status_) return false;
        status_ = data;
        return true;
    }

    int Hit(float x, float y) const
    {
        for (size_t i = 0; i < buttons_.size(); ++i)
            if (buttons_[i].area.Contains(x, y)) return static_cast<int>(i);
        return -1;
    }

    void Click(int index)
    {
        if (index >= 0 && index < static_cast<int>(buttons_.size())) buttons_[index].action();
    }

    void SelectTab(size_t index)
    {
        tab_=index;
        selected_=nullptr;
        message_.clear();
        if (tab_ == 3) Refresh();
    }

    void Draw(int hover)
    {
        buttons_.clear();
        Box({0,0,kWidth,kHeight}, kBackground);
        Box({0,0,8,kHeight}, kAccent);
        Text(40,63,t("Galaxy XR Companion"),42,kLight,true);
        for (size_t i=0; i<std::size(kTabs); ++i) {
            const auto title=std::string(t(kTabs[i].name)) + (drafts_[i].empty() ? "" : " •");
            Button({40+198*static_cast<int>(i),81,188,44},title,[this,i] { SelectTab(i); },i==tab_);
        }
        if (status_.contains("error")) {
            Text(42,178,status_["error"].get<std::string>(),21,kLight);
            Button({42,208,162,45},t("Refresh"),[this] { Refresh(); });
        } else if (selected_) {
            DrawKeypad();
        } else if (tab_ == 3) {
            DrawDebug();
        } else if (tab_ == 4) {
            DrawSetup();
        } else if (status_.contains("requests")) {
            const auto& tab=kTabs[tab_];
            for (size_t i=0; i<tab.count; ++i) DrawField(tab.fields[i],150+static_cast<int>(i)*42);
            Button({40,578,330,48},t("Save for next SteamVR launch"),[this] { Save(); },!Draft().empty());
            Button({387,578,155,48},t("Revert edits"),[this] { Draft().clear(); message_.clear(); });
            if (tab_<2) Button({558,578,175,48},t("Load defaults"),[this] { Defaults(); });
            if (tab_==2) Button({558,578,245,48},t("Discard queued settings"),
                               [this] { Action("discard"); });
        }
        if (!status_.contains("error") && !selected_) {
            const std::string notice = !message_.empty() ? message_
                : status_.value("pending",false) ? t("Changes queued. Start SteamVR through the Companion or its Steam launch hook.")
                : tab_==0 && status_.value("expert",false) ? t("Expert settings control the SteamVR render size.")
                : tab_==1 && !status_.value("color_available",false) ? t("Vulkan image processing is unavailable in this package.")
                : tab_<3 ? t("Edits apply on the next SteamVR launch.") : "";
            Text(42,665,notice,19,kMuted);
        }
        if (hover >= 0 && hover < static_cast<int>(buttons_.size())) {
            const auto b = buttons_[hover].area;
            cairo_set_source_rgb(cr_, kAccent.r,kAccent.g,kAccent.b);
            cairo_set_line_width(cr_,2);
            cairo_rectangle(cr_,b.x+1,b.y+1,b.w-2,b.h-2);
            cairo_stroke(cr_);
        }
    }

    cairo_surface_t* Surface() { return surface_; }

    std::vector<uint32_t> Pixels()
    {
        cairo_surface_flush(surface_);
        const auto* data = cairo_image_surface_get_data(surface_);
        const int stride = cairo_image_surface_get_stride(surface_);
        std::vector<uint32_t> rgba(kWidth*kHeight);
        // Cairo RGB24 stores BGR on x86-64. SteamVR expects opaque RGBA bytes.
        for (int y = 0; y < kHeight; ++y) {
            const auto* row = reinterpret_cast<const uint32_t*>(data + y*stride);
            for (int x = 0; x < kWidth; ++x) {
                const auto pixel = row[x];
                rgba[y*kWidth+x] = 0xff000000u | ((pixel & 0xffu) << 16) |
                    (pixel & 0xff00u) | ((pixel >> 16) & 0xffu);
            }
        }
        return rgba;
    }

private:
    struct ButtonTarget { Rect area; std::function<void()> action; };
    void Box(Rect rect, Color color)
    {
        cairo_set_source_rgb(cr_,color.r,color.g,color.b);
        cairo_rectangle(cr_,rect.x,rect.y,rect.w,rect.h);
        cairo_fill(cr_);
    }
    void Text(int x, int baseline, std::string text, int size, Color color, bool bold=false)
    {
        cairo_select_font_face(cr_,"Sans",CAIRO_FONT_SLANT_NORMAL,bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr_,size);
        cairo_set_source_rgb(cr_,color.r,color.g,color.b);
        cairo_save(cr_);
        cairo_rectangle(cr_, x,baseline-size,kWidth-x-20,size+10);
        cairo_clip(cr_);
        cairo_move_to(cr_,x,baseline);
        cairo_show_text(cr_,text.c_str());
        cairo_restore(cr_);
    }
    void Button(Rect rect, const std::string& label, std::function<void()> action, bool primary=false)
    {
        Box(rect,primary ? kAccent : kPanel);
        cairo_select_font_face(cr_,"Sans",CAIRO_FONT_SLANT_NORMAL,CAIRO_FONT_WEIGHT_BOLD);
        int size=20;
        cairo_set_font_size(cr_,size);
        cairo_text_extents_t extents{};
        cairo_text_extents(cr_,label.c_str(),&extents);
        if (extents.x_advance > rect.w-14) {
            size=std::max(13,static_cast<int>(size*(rect.w-14)/extents.x_advance));
            cairo_set_font_size(cr_,size);
            cairo_text_extents(cr_,label.c_str(),&extents);
        }
        cairo_save(cr_);
        cairo_rectangle(cr_,rect.x+4,rect.y,rect.w-8,rect.h);
        cairo_clip(cr_);
        Text(rect.x+std::max(5,static_cast<int>((rect.w-extents.x_advance)/2)),
            rect.y+rect.h/2+size/3,label,size,primary ? kDark : kLight,true);
        cairo_restore(cr_);
        buttons_.push_back({rect,std::move(action)});
    }
    Json& Draft() { return drafts_[tab_]; }

    const Json& Value(const char* key)
    {
        return Draft().contains(key) ? Draft().at(key) : status_["requests"].at(key);
    }

    bool Editable(const std::string& key)
    {
        if (tab_==0) {
            if (key=="gameLinkLayout") return !Value("controllerBypass").get<bool>();
            if (key=="nativeResolution") return !status_.value("expert",false);
            if (key=="renderWidth" || key=="renderHeight")
                return !status_.value("expert",false) && Value("nativeResolution").get<bool>();
        }
        if (tab_==1) {
            if (key=="sharpeningStrength") return Value("useSharpening").get<bool>();
            if (!IsSharpening(key))
                return status_.value("color_available",false) && (key=="enabled" || Value("enabled").get<bool>());
        }
        return true;
    }

    static std::string Number(double value, int precision)
    {
        char text[48];
        std::snprintf(text,sizeof(text),"%.*f",precision,value);
        return text;
    }

    void DrawField(const Field& field,int y)
    {
        const bool editable=Editable(field.key);
        const auto& value=Value(field.key);
        Box({40,y,980,38},kRow);
        Text(56,y+26,t(field.label),22,editable ? kLight : kMuted);
        if (!field.step) {
            const bool enabled=value.get<bool>();
            if (editable)
                Button({847,y+2,154,34},enabled ? t("On") : t("Off"),
                    [this,key=field.key,enabled] { Set(key,!enabled); },enabled);
            else Text(880,y+25,enabled ? t("On") : t("Off"),20,kMuted);
            return;
        }
        const double display=value.get<double>()*field.scale;
        const std::string shown=Number(display,field.decimals);
        if (!editable) {
            Text(815,y+25,shown+field.unit,20,kMuted);
            return;
        }
        Button({737,y+2,56,34},"−",[this,field,display] { SetNumber(field,display-field.step); });
        Button({802,y+2,139,34},shown+field.unit,[this,selected=&field,shown] {
            selected_=selected;
            digits_=shown;
            replace_digits_=true;
        });
        Button({950,y+2,51,34},"+",[this,field,display] { SetNumber(field,display+field.step); });
    }

    void DrawDebug()
    {
        DrawEncoder();
        const auto summary=status_.value("summary",Json::object());
        if (summary.contains("surface")) {
            const auto& size=summary["surface"];
            Text(42,270,std::string(t("Last logged encoder surface"))+"  "+size[0].dump()+" × "+size[1].dump(),22,kLight);
        }
        if (summary.contains("views")) {
            const auto& v=summary["views"];
            Text(42,311,std::string(t("Inner and outer views"))+"  "+v[0].dump()+" × "+v[1].dump()+
                "  /  "+v[2].dump()+" × "+v[3].dump(),22,kLight);
        }
        if (summary.contains("sample")) {
            const auto& sample=summary["sample"];
            Text(42,352,std::string(t("Last frame sample"))+"  "+sample[0].dump()+" "+t("frames")+
                ", "+sample[1].dump()+" "+t("late"),22,kLight);
        }
        if (summary.contains("refresh"))
            Text(42,393,std::string(t("Headset refresh"))+"  "+Number(summary["refresh"].get<double>(),2)+" Hz",22,kLight);
        if (summary.contains("slices"))
            Text(42,434,std::string(t("Encoder slices"))+"  "+summary["slices"].dump(),22,kLight);
        if (summary.contains("rate_control")) {
            const auto mode=summary["rate_control"].get<int>();
            Text(42,475,std::string(t("Encoder rate control"))+"  "+
                (mode==4 ? t("VBR") : mode==2 ? t("CBR") : t("Disabled")),22,kLight);
        }
        Button({40,578,160,48},t("Refresh"),[this] { Refresh(); });
    }

    void DrawSetup()
    {
        Text(42,173,t("SteamVR add-on"),25,kLight,true);
        Text(42,210,status_.value("driver_registered",false) ? t("GalaxyXRNative is registered.")
                 : t("GalaxyXRNative registration is required."),21,kMuted);
        const auto runtime=status_.value("runtime","");
        if (!runtime.empty()) Text(42,244,runtime,17,kMuted);
        Text(42,305,t("Vulkan layer"),25,kLight,true);
        Text(42,342,status_.value("layer_loaded",false) ? t("Vulkan layer loaded in SteamVR.")
             : status_.value("layer_registered",false) ? t("Vulkan layer registered. Use the launch options to load it in SteamVR.")
             : t("Vulkan layer registration is required."),21,kMuted);
        Button({42,380,450,46},t("Copy encoder diagnostics launch options"),[this] { Action("encoder"); });
        Button({510,380,450,46},t("Copy image processing launch options"),[this] { Action("color"); });
        Button({42,439,255,46},t("Copy Steam launch hook"),[this] { Action("startup"); });
        Button({42,578,275,48},t("Open desktop Companion"),[this] { Action("desktop"); });
        Text(42,533,t("Use the desktop Companion for add-on registration and SteamVR startup."),20,kMuted);
    }

    void DrawEncoder()
    {
        if (auto encoder = status_.find("encoder"); encoder != status_.end() && encoder->is_object()) {
            const auto prefix = status_.value("current_session",false) ? t("Current capture") : t("Last capture");
            const std::string details = std::string(prefix)+"  ·  "+encoder->value("codec","")+"  ·  "+
                std::to_string(encoder->value("luma_bits",0))+"/"+std::to_string(encoder->value("chroma_bits",0))+
                " "+t("bits luma/chroma")+"  ·  "+
                std::to_string(encoder->value("width",0))+" × "+std::to_string(encoder->value("height",0));
            Text(42,177,details,21,kLight);
            const auto average = encoder->value("average_bps",int64_t{0});
            const auto peak = encoder->value("peak_bps",int64_t{0});
            char rates[160];
            if (average && peak) {
                std::snprintf(rates,sizeof(rates),t("Vulkan targets: %.1f Mbit/s average · %.1f Mbit/s peak"),
                    average/1e6,peak/1e6);
                Text(42,213,rates,19,kMuted);
            }
            if (const auto size=encoder->value("keyframe_budget_bytes",0); size>0)
                Text(42,243,std::string(t("Vulkan keyframe budget"))+"  "+std::to_string(size)+" "+t("bytes"),19,kMuted);
        } else {
            Text(42,177,t("Encoder diagnostics appear after a Vulkan capture."),21,kMuted);
        }
    }
    void DrawKeypad()
    {
        const auto& field=*selected_;
        const auto& limit=status_["limits"].at(field.key);
        Text(42,247,t(field.label),30,kLight,true);
        Text(42,285,Number(limit[0].get<double>()*field.scale,field.decimals)+"–"+
            Number(limit[1].get<double>()*field.scale,field.decimals),19,kMuted);
        Box({42,322,270,55},kRow);
        Text(58,362,digits_,31,kAccent,true);
        for (int digit=1; digit<=9; ++digit) {
            const int i=digit-1;
            Button({430+(i%3)*114,230+(i/3)*81,100,67},std::to_string(digit),[this,digit] {
                Append(static_cast<char>('0'+digit));
            });
        }
        Button({430,473,100,67},"0",[this] { Append('0'); });
        Button({544,473,100,67},"⌫",[this] {
            if (!digits_.empty()) digits_.pop_back();
            replace_digits_=false;
        });
        Button({658,473,100,67},t("Set"),[this] {
            char* end=nullptr;
            const double value=std::strtod(digits_.c_str(),&end);
            if (end!=digits_.c_str() && !*end) SetNumber(*selected_,value);
            selected_=nullptr;
        },true);
        if (field.decimals)
            Button({430,550,100,57},".",[this] { if (digits_.find('.')==std::string::npos || replace_digits_) Append('.'); });
        if (limit[0].get<double>() < 0)
            Button({544,550,100,57},"+/−",[this] {
                if (!digits_.empty() && digits_.front()=='-') digits_.erase(0,1);
                else digits_.insert(0,1,'-');
                replace_digits_=false;
            });
        Button({42,414,160,48},t("Cancel"),[this] { selected_=nullptr; });
    }

    void Append(char c)
    {
        if (replace_digits_) digits_.clear();
        replace_digits_=false;
        if (digits_.size()<8) digits_+=c;
    }

    void Set(const char* key, Json value)
    {
        message_.clear();
        if (value==status_["requests"].at(key)) Draft().erase(key);
        else Draft()[key]=std::move(value);
    }

    void SetNumber(const Field& field,double display)
    {
        const auto& limit=status_["limits"].at(field.key);
        const double precision=std::pow(10.0,field.decimals);
        const double bounded=std::clamp(std::round(display*precision)/precision/field.scale,
            limit[0].get<double>(),limit[1].get<double>());
        if (!field.decimals && field.scale==1) Set(field.key,static_cast<int>(bounded));
        else Set(field.key,bounded);
    }

    void Defaults()
    {
        const auto& tab=kTabs[tab_];
        for (size_t i=0; i<tab.count; ++i) {
            const auto key=tab.fields[i].key;
            if (tab_==0 && status_.value("expert",false) &&
                (std::string_view(key)=="nativeResolution" || std::string_view(key)=="renderWidth" || std::string_view(key)=="renderHeight")) continue;
            if (tab_==1 && !IsSharpening(key) && !status_.value("color_available",false)) continue;
            Set(key,status_["defaults"].at(key));
        }
    }

    bool SaveGroup(const Json& values,bool& queued)
    {
        if (values.empty()) return true;
        const auto result=Companion(package_,"--dashboard-save",&values);
        if (result.contains("error")) {
            message_=result["error"].get<std::string>();
            Refresh();
            return false;
        }
        queued=queued || result.value("queued",false);
        for (const auto& item: values.items()) Draft().erase(item.key());
        return true;
    }

    void Save()
    {
        if (Draft().empty()) return;
        Json local=Json::object(), sharpening=Json::object();
        for (const auto& item: Draft().items())
            (tab_==1 && IsSharpening(item.key()) ? sharpening : local)[item.key()]=item.value();
        bool queued=false;
        if (!SaveGroup(local,queued) || !SaveGroup(sharpening,queued)) return;
        message_=queued ? t("Queued. Use Companion Start SteamVR or its Steam launch hook.")
                        : t("Saved for next SteamVR launch.");
        Refresh();
    }

    void Action(const char* action)
    {
        const Json argument=action;
        const auto result=Companion(package_,"--dashboard-action",&argument);
        message_=result.contains("error") ? result["error"].get<std::string>() : result.value("message","");
        Refresh();
    }
    fs::path package_;
    cairo_surface_t* surface_=cairo_image_surface_create(CAIRO_FORMAT_RGB24,kWidth,kHeight);
    cairo_t* cr_=cairo_create(surface_);
    Json status_=Json::object();
    std::array<Json,std::size(kTabs)> drafts_{Json::object(),Json::object(),Json::object(),Json::object(),Json::object()};
    std::vector<ButtonTarget> buttons_;
    std::string message_,digits_;
    size_t tab_=0;
    const Field* selected_=nullptr;
    bool replace_digits_=false;
};

int Register(const fs::path& package)
{
    auto* applications = vr::VRApplications();
    if (!applications) return 1;
    auto result = applications->AddApplicationManifest((package/"galaxyxr-dashboard.vrmanifest").c_str());
    if (result == vr::VRApplicationError_None)
        result = applications->SetApplicationAutoLaunch(kAppKey,true);
    if (result != vr::VRApplicationError_None) {
        std::cerr << applications->GetApplicationsErrorNameFromEnum(result) << '\n';
        return 1;
    }
    if (!applications->IsApplicationInstalled(kAppKey) || !applications->GetApplicationAutoLaunch(kAppKey))
        return 1;
    std::cout << "Galaxy XR Dashboard registered for SteamVR auto-launch\n";
    return 0;
}

int Dashboard(Page& page, const fs::path& package, pid_t server)
{
    auto* overlay = vr::VROverlay();
    if (!overlay) return 1;
    vr::VROverlayHandle_t main{}, thumb{};
    if (overlay->FindOverlay(kAppKey,&main) == vr::VROverlayError_None) return 0;
    auto error = overlay->CreateDashboardOverlay(kAppKey,"Galaxy XR Companion",&main,&thumb);
    if (error != vr::VROverlayError_None) {
        std::cerr << overlay->GetOverlayErrorNameFromEnum(error) << '\n';
        return 1;
    }
    overlay->SetOverlayWidthInMeters(main,2.4f);
    overlay->SetOverlayInputMethod(main,vr::VROverlayInputMethod_Mouse);
    vr::HmdVector2_t size{float(kWidth),float(kHeight)};
    overlay->SetOverlayMouseScale(main,&size);
    overlay->SetOverlayFromFile(thumb,(package/"galaxyxr-dashboard.png").c_str());
    if (auto* applications = vr::VRApplications(); applications && applications->IsApplicationInstalled(kAppKey))
        applications->IdentifyApplication(getpid(),kAppKey);
    page.Refresh();
    std::cout << "Galaxy XR dashboard overlay created" << std::endl;

    int hover=-1, down=-1;
    page.Draw(-1);
    auto pixels=page.Pixels();
    error=overlay->SetOverlayRaw(main,pixels.data(),kWidth,kHeight,4);
    bool failed=error != vr::VROverlayError_None;
    if (failed) std::cerr << overlay->GetOverlayErrorNameFromEnum(error) << '\n';
    else std::cout << "Galaxy XR dashboard texture uploaded" << std::endl;
    bool dirty=failed, was_visible=false;
    auto refresh=Clock::now();
    while (vr::VRSystem() && kill(server, 0) == 0) {
        vr::VREvent_t event{};
        bool quit=false;
        while (vr::VRSystem()->PollNextEvent(&event,sizeof(event))) {
            if (event.eventType == vr::VREvent_Quit) {
                vr::VRSystem()->AcknowledgeQuit_Exiting();
                quit=true;
            }
        }
        if (quit) break;
        while (overlay->PollNextOverlayEvent(main,&event,sizeof(event))) {
            if (event.eventType == vr::VREvent_OverlayShown) {
                dirty=true;
                continue;
            }
            if (event.eventType == vr::VREvent_OverlayHidden) {
                hover=down=-1;
                continue;
            }
            if (event.eventType != vr::VREvent_MouseMove &&
                event.eventType != vr::VREvent_MouseButtonDown && event.eventType != vr::VREvent_MouseButtonUp)
                continue;
            const int hit=page.Hit(event.data.mouse.x,kHeight-event.data.mouse.y);
            if (event.eventType == vr::VREvent_MouseMove && hover != hit) {
                hover=hit;
                dirty=true;
            }
            if (event.eventType == vr::VREvent_MouseButtonDown && event.data.mouse.button == vr::VRMouseButton_Left) down=hit;
            if (event.eventType == vr::VREvent_MouseButtonUp && event.data.mouse.button == vr::VRMouseButton_Left) {
                if (down == hit && hit >= 0) {
                    page.Click(hit);
                    dirty=true;
                }
                down=-1;
            }
        }
        const bool visible=overlay->IsOverlayVisible(main);
        if (visible) {
            if (!was_visible || Clock::now() >= refresh) {
                dirty=page.Refresh() || dirty;
                refresh=Clock::now()+std::chrono::seconds(2);
            }
            if (dirty || !was_visible) {
                page.Draw(hover);
                pixels=page.Pixels();
                error=overlay->SetOverlayRaw(main,pixels.data(),kWidth,kHeight,4);
                if (error != vr::VROverlayError_None && !failed)
                    std::cerr << overlay->GetOverlayErrorNameFromEnum(error) << '\n';
                failed=error != vr::VROverlayError_None;
                dirty=failed;
            }
        }
        was_visible=visible;
        std::this_thread::sleep_for(std::chrono::milliseconds(failed ? 220 : 30));
    }
    overlay->DestroyOverlay(main);
    overlay->DestroyOverlay(thumb);
    return 0;
}
} // namespace

int main(int argc,char** argv)
{
    const auto package=fs::canonical("/proc/self/exe").parent_path().parent_path().parent_path();
    Page page(package);
    if ((argc == 3 || argc == 4) && std::string(argv[1]) == "--preview") {
        if (argc == 4 && argv[3][0] >= '0' && argv[3][0] < '0' + std::size(kTabs)) page.SelectTab(argv[3][0]-'0');
        page.Refresh();
        page.Draw(-1);
        return cairo_surface_write_to_png(page.Surface(),argv[2]) == CAIRO_STATUS_SUCCESS ? 0 : 1;
    }
    const bool registration=argc == 2 && std::string(argv[1]) == "--register";
    if (argc != 1 && !registration) return 2;
    const auto server=SteamVRServer();
    if (!server) {
        std::cerr << t("Open SteamVR before enabling the dashboard panel.") << '\n';
        return 1;
    }
    vr::EVRInitError error=vr::VRInitError_None;
    bool waiting=false;
    do {
        vr::VR_Init(&error,registration ? vr::VRApplication_Utility : vr::VRApplication_Overlay);
        if (registration || (error != vr::VRInitError_Driver_WirelessHmdNotConnected
                             && error != vr::VRInitError_Init_HmdNotFound
                             && error != vr::VRInitError_Init_HmdNotFoundPresenceFailed))
            break;
        if (!waiting) std::cout << t("Waiting for the SteamVR headset.") << std::endl;
        waiting=true;
        std::this_thread::sleep_for(std::chrono::seconds(2));
    } while (kill(server,0) == 0);
    if (error != vr::VRInitError_None) {
        std::cerr << vr::VR_GetVRInitErrorAsEnglishDescription(error) << '\n';
        return 1;
    }
    const int result=registration ? Register(package) : Dashboard(page,package,server);
    vr::VR_Shutdown();
    return result;
}
