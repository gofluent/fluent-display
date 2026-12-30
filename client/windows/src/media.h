#pragma once

#include "common.h"
#include "rtp.h"

#include <memory>
#include <string>

namespace fd {

// Decodeert H.264/HEVC access units met een Media Foundation MFT (bij voorkeur via
// D3D11/DXVA) en rendert het nieuwste frame met een D3D11 VideoProcessor naar een
// Win32-swapchain. Alle D3D11/MF-objecten leven op de eigen media-thread.
class MediaEngine {
public:
    MediaEngine(Metrics& metrics, FrameQueue& queue, RtpSession& rtp);
    ~MediaEngine();

    MediaEngine(const MediaEngine&) = delete;
    MediaEngine& operator=(const MediaEngine&) = delete;

    // Start de media-thread voor het opgegeven preview-HWND. Wacht kort tot het
    // D3D11-device en de swapchain zijn aangemaakt.
    bool Start(HWND previewWindow, std::wstring& error);
    void Stop();
    bool IsRunning() const;

    void SetVSync(bool enabled);
    bool VSync() const;

    // Maakt het video-oppervlak onmiddellijk leeg (zwart met statusmelding), stopt de
    // verwerking van oude frames en reset decoder/queues. Veilig vanuit de UI-thread.
    void ClearVideo(const std::wstring& statusMessage);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace fd
