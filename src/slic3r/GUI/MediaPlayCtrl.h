//
//  MediaPlayCtrl.h
//  libslic3r_gui
//
//  Created by cmguo on 2021/12/7.
//

#ifndef MediaPlayCtrl_h
#define MediaPlayCtrl_h

#include "WebRtcMediaController.hpp"
#include "slic3r/Utils/IPrinterAgent.hpp"

#include <wx/gdicmn.h>
#include <wx/mediactrl.h>
#include <wx/event.h>
#include <functional>
#include <string>
#include <memory>
#include <cstdint>
#include <vector>
#include <wx/datetime.h>
#include <wx/panel.h>

#include <boost/thread.hpp>
#include <boost/thread/condition_variable.hpp>

#include <deque>
#include <set>
#include <wx/string.h>

class wxMediaCtrl3;
class wxShowEvent;
class wxWindow;
namespace Slic3r::GUI { class IMediaController; }

class Button;
class Label;

namespace Slic3r {

class MachineObject;

namespace GUI {

// Whether a printer agent's camera plays the URL the agent gives (HTTP, HTTPS, snapshot or RTSP), not a Bambu Lab tunnel
bool plays_agent_camera_url(CameraStreamMode mode);

class MediaPlayCtrl : public wxPanel
{
public:
    MediaPlayCtrl(wxWindow *parent, wxMediaCtrl3 *media_ctrl, const wxPoint &pos = wxDefaultPosition, const wxSize &size = wxDefaultSize);

    ~MediaPlayCtrl();

    void SetMachineObject(MachineObject * obj);

    void SetWebMediaController(IMediaController *ctrl);

    void StopWebStream();

    // Stops playback for a view switch: not a stream failure, so it leaves no retry count,
    // back-off or LAN dialog behind.
    void StopPlayback();

    bool IsStreaming() const;

    // Whether the camera plays or is starting, as opposed to stopped
    bool IsPlaying() const { return m_last_state != MEDIASTATE_IDLE; }

    void ToggleStream();

    void msw_rescale();

    void jump_to_play();

    // Whether a refresh starts the preview by itself: only for an agent that opts in to camera autoplay, until the
    // user stops it, and for at most three attempts in a row (Stop() spaces out the ones after a refused connection).
    static bool autoplay_due(const IPrinterAgent* agent, bool user_stopped, int failed_attempts);

    // Whether a click on the video area plays or stops the preview: only for an agent that opts in to camera autoplay,
    // and only when the button went down on the video too, not when a drag from elsewhere ends there.
    static bool click_toggles_play(const IPrinterAgent* agent, bool pressed_on_video);

    // The view shows again or the printer is back online: an agent that opts in to camera autoplay plays at the next
    // refresh, past the back-off and the failed attempts of the earlier preview. Others keep their retry timing.
    static void reset_autoplay(const IPrinterAgent* agent, wxDateTime& next_retry, int& failed_attempts);
    void reset_autoplay() { reset_autoplay(printer_agent().get(), m_next_retry, m_failed_retry); }

    // The local camera played for an agent that opts in to camera autoplay ends: the stream mode left it, or another
    // printer was selected. Returns whether there was one; its URL and a stop by click are then forgotten, so the same
    // camera coming back, or the next printer's, is a new camera that plays by itself. Others keep both.
    static bool end_autoplay_camera(bool& autoplay_camera, std::string& camera_url, bool& user_stopped);
    // The camera played for camera_machine and the printer selected now is selected, "" for none: whether its camera
    // ends (end_autoplay_camera()) because another printer, or none, is selected.
    static bool selection_ends_camera(const std::string& camera_machine,
                                      const std::string& selected,
                                      bool& autoplay_camera,
                                      std::string& camera_url,
                                      bool& user_stopped);
    // Every refresh of the Device tab, before it returns for a printer that connects or is offline, which reaches
    // SetMachineObject() only once it is online: a camera that selection_ends_camera() ends stops at once, whichever
    // path selected the other printer.
    void follow_selected_printer(const std::string& selected);

protected:
    void onStateChanged(wxMediaEvent & event);

    void Play();

    void Stop(wxString const &msg = {}, wxString const &msg2 = {});

    void TogglePlay();

    void SetStatus(wxString const &msg, bool hyperlink = true);
    void on_webrtc_status(WebRtcMediaController::Status status);

private:
    void load();

    void on_show_hide(wxShowEvent & evt);

    // Bound on m_media_ctrl, a sibling that can outlive this control, and unbound in the destructor.
    void on_video_mouse(wxMouseEvent& e);

    // The picture shown before the camera plays: Bambu's for a Bambu printer preset, Orca's otherwise.
    void update_idle_image();

    void media_proc();

    static bool start_stream_service(bool *need_install = nullptr);

    static bool get_stream_url(std::string *url = nullptr);

    CameraStreamMode current_mode() const;
    static std::shared_ptr<IPrinterAgent> printer_agent();
    void set_active_media_controller(CameraStreamMode mode);

private:
    static inline const wxMediaState MEDIASTATE_IDLE = static_cast<wxMediaState>(3);
    static inline const wxMediaState MEDIASTATE_INITIALIZING = static_cast<wxMediaState>(4);
    static inline const wxMediaState MEDIASTATE_LOADING = static_cast<wxMediaState>(5);
    static inline const wxMediaState MEDIASTATE_BUFFERING = static_cast<wxMediaState>(6);

    // token
    std::shared_ptr<int> m_token = std::make_shared<int>(0);

    wxMediaCtrl3 * m_media_ctrl;
    IMediaController * m_active_media_controller = nullptr;
    IMediaController * m_web_ctrl = nullptr;
    std::unique_ptr<WebRtcMediaController> m_webrtc_ctrl;
    CameraStreamMode m_last_mode = CameraStreamMode::none;
    std::uint64_t m_webrtc_epoch = 0;
    std::string m_agent_camera_url;
    CameraOrientation m_agent_camera_orientation;
    bool m_autoplay_camera = false; // m_agent_camera_url is the camera of an agent that opts in to camera autoplay
    bool m_web_user_stopped = false;
    bool m_video_pressed = false; // the left button went down on the video and has not left it
    wxMediaState m_last_state = MEDIASTATE_IDLE;
    std::string m_machine;
    int m_lan_proto = 0;
    std::string m_lan_ip;
    std::string m_lan_user;
    std::string m_lan_passwd;
    std::string m_dev_ver;
    std::string m_tutk_state;
    bool m_camera_exists = false;
    bool m_lan_mode = false;
    int m_remote_proto = 0;
    bool m_device_busy = false;
    bool m_disable_lan = false;
    wxString m_url;

    struct MediaTask {
        wxString command;
        IMediaController *controller = nullptr;
        std::function<void()> run; // for the "<run>" command
    };
    std::deque<MediaTask> m_tasks;
    boost::mutex m_mutex;
    boost::condition_variable m_cond;
    boost::thread m_thread;

    bool m_streaming = false;
    bool m_user_triggered = false;
    int m_failed_retry = 0;
    int m_failed_code = 0;
    std::vector<double> m_stat;
    std::set<int> m_last_failed_codes;
    wxDateTime    m_last_user_play;
    wxDateTime    m_next_retry;

    ::Button *m_button_play;
    ::Label * m_label_stat;
    ::Label * m_label_status;
};

}}

#endif /* MediaPlayCtrl_h */
