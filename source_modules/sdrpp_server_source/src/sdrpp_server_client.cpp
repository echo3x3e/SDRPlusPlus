#include "sdrpp_server_client.h"
#include <volk/volk.h>
#include <cstring>
#include <utils/flog.h>
#include <core.h>

using namespace std::chrono_literals;

namespace server {
    Client::Client(std::shared_ptr<net::Socket> sock, dsp::stream<dsp::complex_t>* out) {
        this->sock = sock;
        output = out;

        // Allocate buffers
        rbuffer = new uint8_t[SERVER_MAX_PACKET_SIZE];
        sbuffer = new uint8_t[SERVER_MAX_PACKET_SIZE];

        // Initialize headers
        r_pkt_hdr = (PacketHeader*)rbuffer;
        r_pkt_data = &rbuffer[sizeof(PacketHeader)];
        r_cmd_hdr = (CommandHeader*)r_pkt_data;
        r_cmd_data = &rbuffer[sizeof(PacketHeader) + sizeof(CommandHeader)];

        s_pkt_hdr = (PacketHeader*)sbuffer;
        s_pkt_data = &sbuffer[sizeof(PacketHeader)];
        s_cmd_hdr = (CommandHeader*)s_pkt_data;
        s_cmd_data = &sbuffer[sizeof(PacketHeader) + sizeof(CommandHeader)];

        // Initialize decompressor
        dctx = ZSTD_createDCtx();

        // Initialize DSP
        decompIn.setBufferSize(STREAM_BUFFER_SIZE*sizeof(dsp::complex_t) + 8);
        decompIn.clearWriteStop();
        decomp.init(&decompIn);
        link.init(&decomp.out, output);
        decomp.start();
        link.start();

        // Start worker thread
        workerThread = std::thread(&Client::worker, this);

        // Wait briefly for the server's initial COMMAND_SET_SAMPLERATE before sending COMMAND_GET_UI
        {
            std::unique_lock<std::mutex> lck(initSrMtx);
            initSrCnd.wait_for(lck, 500ms, [&]() { return initSrReceived; });
        }

        // Ask for a UI
        int res = getUI();
        if (res < 0) {
            // Close client
            close();

            // Throw error
            switch (res) {
            case CONN_ERR_TIMEOUT:
                throw std::runtime_error("Timed out");
            case CONN_ERR_BUSY:
                throw std::runtime_error("Server busy");
            default:
                throw std::runtime_error("Unknown error");
            }
        }
    }

    Client::~Client() {
        close();
        ZSTD_freeDCtx(dctx);
        delete[] rbuffer;
        delete[] sbuffer;
    }

    void Client::showMenu() {
        std::string diffId = "";
        SmGui::DrawListElem diffValue;
        bool syncRequired = false;
        {
            std::lock_guard<std::mutex> lck(dlMtx);
            dl.draw(diffId, diffValue, syncRequired);
        }

        if (!diffId.empty()) {
            std::lock_guard<std::recursive_mutex> clck(cmdMtx);
            // Save ID
            SmGui::DrawListElem elemId;
            elemId.type = SmGui::DRAW_LIST_ELEM_TYPE_STRING;
            elemId.str = diffId;

            // Encore packet
            int size = 0;
            s_cmd_data[size++] = syncRequired;
            size += SmGui::DrawList::storeItem(elemId, &s_cmd_data[size], SERVER_MAX_PACKET_SIZE - size);
            size += SmGui::DrawList::storeItem(diffValue, &s_cmd_data[size], SERVER_MAX_PACKET_SIZE - size);

            // Send
            if (syncRequired) {
                flog::warn("Action requires resync");
                auto waiter = awaitCommandAck(COMMAND_UI_ACTION);
                sendCommand(COMMAND_UI_ACTION, size);
                if (waiter->await(PROTOCOL_TIMEOUT_MS)) {
                    std::lock_guard lck(dlMtx);
                    dl.load(r_cmd_data, r_pkt_hdr->size - sizeof(PacketHeader) - sizeof(CommandHeader));
                }
                else {
                    flog::error("Timeout out after asking for UI");
                }
                waiter->handled();
                flog::warn("Resync done");
            }
            else {
                flog::warn("Action does not require resync");
                sendCommand(COMMAND_UI_ACTION, size);
            }
        }
    }

    void Client::setFrequency(double freq) {
        if (!isOpen()) { return; }
        std::lock_guard<std::recursive_mutex> clck(cmdMtx);
        *(double*)s_cmd_data = freq;
        auto waiter = awaitCommandAck(COMMAND_SET_FREQUENCY);
        sendCommand(COMMAND_SET_FREQUENCY, sizeof(double));
        waiter->await(PROTOCOL_TIMEOUT_MS);
        waiter->handled();
    }

    double Client::getSampleRate() {
        return currentSampleRate;
    }

    void Client::setSampleType(dsp::compression::PCMType type) {
        if (!isOpen()) { return; }
        std::lock_guard<std::recursive_mutex> clck(cmdMtx);
        s_cmd_data[0] = type;
        sendCommand(COMMAND_SET_SAMPLE_TYPE, 1);
    }

    void Client::setCompression(bool enabled) {
        if (!isOpen()) { return; }
        std::lock_guard<std::recursive_mutex> clck(cmdMtx);
        s_cmd_data[0] = enabled;
        sendCommand(COMMAND_SET_COMPRESSION, 1);
    }

    void Client::start() {
        if (!isOpen()) { return; }
        std::lock_guard<std::recursive_mutex> clck(cmdMtx);
        sendCommand(COMMAND_START, 0);
        getUI();
    }

    void Client::stop() {
        if (!isOpen()) { return; }
        std::lock_guard<std::recursive_mutex> clck(cmdMtx);
        sendCommand(COMMAND_STOP, 0);
        getUI();
    }

    void Client::close() {
        // Stop worker
        decompIn.stopWriter();
        if (sock) { sock->close(); }
        if (workerThread.joinable()) { workerThread.join(); }
        decompIn.clearWriteStop();

        // Stop DSP
        decomp.stop();
        link.stop();
    }

    bool Client::isOpen() {
        return sock && sock->isOpen();
    }

    void Client::worker() {
        while (true) {
            // Receive header
            if (sock->recv(rbuffer, sizeof(PacketHeader), true) <= 0) {
                break;
            }

            if (r_pkt_hdr->size < sizeof(PacketHeader) || r_pkt_hdr->size > SERVER_MAX_PACKET_SIZE) {
                flog::error("Invalid packet size from server: {0}", r_pkt_hdr->size);
                break;
            }

            // Receive remaining data
            if (sock->recv(&rbuffer[sizeof(PacketHeader)], r_pkt_hdr->size - sizeof(PacketHeader), true, PROTOCOL_TIMEOUT_MS) <= 0) {
                break;
            }

            // Increment data counter
            bytes += r_pkt_hdr->size;

            // Decode packet
            if (r_pkt_hdr->type == PACKET_TYPE_COMMAND) {
                // TODO: Move to command handler
                if (r_cmd_hdr->cmd == COMMAND_SET_SAMPLERATE && r_pkt_hdr->size == sizeof(PacketHeader) + sizeof(CommandHeader) + sizeof(double)) {
                    currentSampleRate = *(double*)r_cmd_data;
                    {
                        std::lock_guard<std::mutex> lck(initSrMtx);
                        initSrReceived = true;
                    }
                    initSrCnd.notify_all();
                    core::setInputSampleRate(currentSampleRate);
                }
                else if (r_cmd_hdr->cmd == COMMAND_DISCONNECT) {
                    flog::error("Asked to disconnect by the server");
                    serverBusy = true;

                    // Cancel waiters
                    std::vector<PacketWaiter*> toBeRemoved;
                    {
                        std::lock_guard<std::mutex> wlck(waitersMtx);
                        for (auto& [waiter, cmd] : commandAckWaiters) {
                            toBeRemoved.push_back(waiter);
                        }
                        for (auto& waiter : toBeRemoved) {
                            commandAckWaiters.erase(waiter);
                        }
                    }
                    for (auto& waiter : toBeRemoved) {
                        waiter->cancel();
                        delete waiter;
                    }
                }
            }
            else if (r_pkt_hdr->type == PACKET_TYPE_COMMAND_ACK) {
                // Notify waiters
                std::vector<PacketWaiter*> toBeRemoved;
                {
                    std::lock_guard<std::mutex> wlck(waitersMtx);
                    for (auto& [waiter, cmd] : commandAckWaiters) {
                        if (cmd != r_cmd_hdr->cmd) { continue; }
                        toBeRemoved.push_back(waiter);
                    }
                    for (auto& waiter : toBeRemoved) {
                        commandAckWaiters.erase(waiter);
                    }
                }
                for (auto& waiter : toBeRemoved) {
                    waiter->notify();
                    delete waiter;
                }
            }
            else if (r_pkt_hdr->type == PACKET_TYPE_BASEBAND) {
                memcpy(decompIn.writeBuf, &rbuffer[sizeof(PacketHeader)], r_pkt_hdr->size - sizeof(PacketHeader));
                if (!decompIn.swap(r_pkt_hdr->size - sizeof(PacketHeader))) { break; }
            }
            else if (r_pkt_hdr->type == PACKET_TYPE_BASEBAND_COMPRESSED) {
                size_t outCount = ZSTD_decompressDCtx(dctx, decompIn.writeBuf, STREAM_BUFFER_SIZE*sizeof(dsp::complex_t)+8, r_pkt_data, r_pkt_hdr->size - sizeof(PacketHeader));
                if (outCount) {
                    if (!decompIn.swap(outCount)) { break; }
                };
            }
            else if (r_pkt_hdr->type == PACKET_TYPE_ERROR) {
                flog::error("SDR++ Server Error: {0}", rbuffer[sizeof(PacketHeader)]);
            }
            else {
                flog::error("Invalid packet type: {0}", r_pkt_hdr->type);
            }
        }

        // Unblock any pending init/command waiters on disconnect
        {
            std::lock_guard<std::mutex> lck(initSrMtx);
            initSrReceived = true;
        }
        initSrCnd.notify_all();

        std::vector<PacketWaiter*> toBeRemoved;
        {
            std::lock_guard<std::mutex> wlck(waitersMtx);
            for (auto& [waiter, cmd] : commandAckWaiters) {
                toBeRemoved.push_back(waiter);
            }
            for (auto& waiter : toBeRemoved) {
                commandAckWaiters.erase(waiter);
            }
        }
        for (auto& waiter : toBeRemoved) {
            waiter->cancel();
            delete waiter;
        }
    }

    int Client::getUI() {
        if (!isOpen()) { return -1; }
        std::lock_guard<std::recursive_mutex> clck(cmdMtx);
        auto waiter = awaitCommandAck(COMMAND_GET_UI);
        sendCommand(COMMAND_GET_UI, 0);
        if (waiter->await(PROTOCOL_TIMEOUT_MS)) {
            std::lock_guard lck(dlMtx);
            dl.load(r_cmd_data, r_pkt_hdr->size - sizeof(PacketHeader) - sizeof(CommandHeader));
        }
        else {
            if (!serverBusy) { flog::error("Timeout out after asking for UI"); };
            waiter->handled();
            return serverBusy ? CONN_ERR_BUSY : CONN_ERR_TIMEOUT;
        }
        waiter->handled();
        return 0;
    }

    static std::vector<std::string> splitNulOptions(const std::string& raw) {
        std::vector<std::string> opts;
        size_t pos = 0;
        while (pos < raw.size()) {
            size_t nul = raw.find('\0', pos);
            if (nul == std::string::npos) {
                opts.push_back(raw.substr(pos));
                break;
            }
            if (nul == pos) { break; }
            opts.push_back(raw.substr(pos, nul - pos));
            pos = nul + 1;
        }
        return opts;
    }

    static int dlStepArgCount(SmGui::DrawStep step) {
        switch (step) {
            case SmGui::DRAW_STEP_COMBO:
            case SmGui::DRAW_STEP_INPUT_TEXT: return 4;
            case SmGui::DRAW_STEP_BUTTON:
            case SmGui::DRAW_STEP_COLUMNS: return 3;
            case SmGui::DRAW_STEP_RADIO_BUTTON:
            case SmGui::DRAW_STEP_CHECKBOX:
            case SmGui::DRAW_STEP_OPEN_POPUP:
            case SmGui::DRAW_STEP_BEGIN_POPUP:
            case SmGui::DRAW_STEP_TABLE_NEXT_ROW: return 2;
            case SmGui::DRAW_STEP_LEFT_LABEL:
            case SmGui::DRAW_STEP_TEXT:
            case SmGui::DRAW_STEP_TABLE_SET_COLUMN_INDEX:
            case SmGui::DRAW_STEP_SET_NEXT_ITEM_WIDTH: return 1;
            case SmGui::DRAW_STEP_INPUT_INT:
            case SmGui::DRAW_STEP_TEXT_COLORED: return 5;
            case SmGui::DRAW_STEP_SLIDER_INT:
            case SmGui::DRAW_STEP_SLIDER_FLOAT_WITH_STEPS:
            case SmGui::DRAW_STEP_SLIDER_FLOAT:
            case SmGui::DRAW_STEP_BEGIN_TABLE: return 6;
            default: return 0;
        }
    }

    nlohmann::json Client::getUIJson() {
        std::lock_guard<std::mutex> lck(dlMtx);
        nlohmann::json widgets = nlohmann::json::array();
        const auto& els = dl.elements;
        int n = (int)els.size();
        for (int i = 0; i < n;) {
            const auto& elem = els[i++];
            if (elem.type != SmGui::DRAW_LIST_ELEM_TYPE_DRAW_STEP) { continue; }
            int argc = dlStepArgCount(elem.step);
            if (i + argc > n) { break; }
            if (elem.step == SmGui::DRAW_STEP_COMBO) {
                auto opts = splitNulOptions(els[i+2].str);
                int idx = els[i+1].i;
                widgets.push_back({
                    {"type", "combo"},
                    {"id", els[i].str},
                    {"index", idx},
                    {"value", (idx >= 0 && idx < (int)opts.size()) ? opts[idx] : ""},
                    {"options", opts},
                    {"force_sync", elem.forceSync}
                });
            }
            else if (elem.step == SmGui::DRAW_STEP_SLIDER_FLOAT_WITH_STEPS) {
                widgets.push_back({
                    {"type", "slider_float_steps"},
                    {"id", els[i].str},
                    {"value", els[i+1].f},
                    {"min", els[i+2].f},
                    {"max", els[i+3].f},
                    {"step", els[i+4].f},
                    {"force_sync", elem.forceSync}
                });
            }
            else if (elem.step == SmGui::DRAW_STEP_SLIDER_FLOAT) {
                widgets.push_back({
                    {"type", "slider_float"},
                    {"id", els[i].str},
                    {"value", els[i+1].f},
                    {"min", els[i+2].f},
                    {"max", els[i+3].f},
                    {"force_sync", elem.forceSync}
                });
            }
            else if (elem.step == SmGui::DRAW_STEP_SLIDER_INT) {
                widgets.push_back({
                    {"type", "slider_int"},
                    {"id", els[i].str},
                    {"value", els[i+1].i},
                    {"min", els[i+2].i},
                    {"max", els[i+3].i},
                    {"force_sync", elem.forceSync}
                });
            }
            else if (elem.step == SmGui::DRAW_STEP_CHECKBOX) {
                widgets.push_back({
                    {"type", "checkbox"},
                    {"id", els[i].str},
                    {"value", els[i+1].b},
                    {"force_sync", elem.forceSync}
                });
            }
            else if (elem.step == SmGui::DRAW_STEP_INPUT_INT) {
                widgets.push_back({
                    {"type", "input_int"},
                    {"id", els[i].str},
                    {"value", els[i+1].i},
                    {"force_sync", elem.forceSync}
                });
            }
            i += argc;
        }
        return widgets;
    }

    bool Client::setUIWidget(const std::string& idOrMatch, const nlohmann::json& value, std::string& err) {
        if (!isOpen()) { err = "not connected"; return false; }

        std::string diffId;
        SmGui::DrawListElem diffVal;
        bool syncRequired = false;

        {
            std::lock_guard<std::mutex> lck(dlMtx);
            auto& els = dl.elements;
            int n = (int)els.size();
            bool found = false;
            for (int pass = 0; pass < 2 && !found; pass++) {
                for (int i = 0; i < n;) {
                    const auto& elem = els[i++];
                    if (elem.type != SmGui::DRAW_LIST_ELEM_TYPE_DRAW_STEP) { continue; }
                    int argc = dlStepArgCount(elem.step);
                    if (i + argc > n) { break; }

                    bool isWidget = (elem.step == SmGui::DRAW_STEP_COMBO ||
                                     elem.step == SmGui::DRAW_STEP_SLIDER_FLOAT_WITH_STEPS ||
                                     elem.step == SmGui::DRAW_STEP_SLIDER_FLOAT ||
                                     elem.step == SmGui::DRAW_STEP_SLIDER_INT ||
                                     elem.step == SmGui::DRAW_STEP_CHECKBOX ||
                                     elem.step == SmGui::DRAW_STEP_INPUT_INT ||
                                     elem.step == SmGui::DRAW_STEP_INPUT_TEXT ||
                                     elem.step == SmGui::DRAW_STEP_BUTTON);
                    if (isWidget) {
                        const std::string& wid = els[i].str;
                        bool match = (pass == 0) ? (wid == idOrMatch) : (wid.find(idOrMatch) != std::string::npos);
                        if (match) {
                            diffId = wid;
                            syncRequired = elem.forceSync;
                            if (elem.step == SmGui::DRAW_STEP_COMBO) {
                                int newIdx = -1;
                                auto opts = splitNulOptions(els[i+2].str);
                                if (value.is_number_integer()) {
                                    newIdx = value.get<int>();
                                }
                                else if (value.is_string()) {
                                    std::string s = value.get<std::string>();
                                    for (int k = 0; k < (int)opts.size(); k++) {
                                        if (opts[k] == s) { newIdx = k; break; }
                                    }
                                }
                                if (newIdx < 0 || newIdx >= (int)opts.size()) {
                                    err = "invalid combo index/option for " + wid;
                                    return false;
                                }
                                els[i+1].i = newIdx;
                                diffVal.type = SmGui::DRAW_LIST_ELEM_TYPE_INT;
                                diffVal.i = newIdx;
                            }
                            else if (elem.step == SmGui::DRAW_STEP_SLIDER_FLOAT_WITH_STEPS || elem.step == SmGui::DRAW_STEP_SLIDER_FLOAT) {
                                float fv = value.get<float>();
                                els[i+1].f = fv;
                                diffVal.type = SmGui::DRAW_LIST_ELEM_TYPE_FLOAT;
                                diffVal.f = fv;
                            }
                            else if (elem.step == SmGui::DRAW_STEP_SLIDER_INT || elem.step == SmGui::DRAW_STEP_INPUT_INT) {
                                int iv = value.get<int>();
                                els[i+1].i = iv;
                                diffVal.type = SmGui::DRAW_LIST_ELEM_TYPE_INT;
                                diffVal.i = iv;
                            }
                            else if (elem.step == SmGui::DRAW_STEP_CHECKBOX) {
                                bool bv = value.get<bool>();
                                els[i+1].b = bv;
                                diffVal.type = SmGui::DRAW_LIST_ELEM_TYPE_BOOL;
                                diffVal.b = bv;
                            }
                            else if (elem.step == SmGui::DRAW_STEP_INPUT_TEXT) {
                                std::string sv = value.get<std::string>();
                                els[i+1].str = sv;
                                diffVal.type = SmGui::DRAW_LIST_ELEM_TYPE_STRING;
                                diffVal.str = sv;
                            }
                            else if (elem.step == SmGui::DRAW_STEP_BUTTON) {
                                diffVal.type = SmGui::DRAW_LIST_ELEM_TYPE_BOOL;
                                diffVal.b = true;
                            }
                            found = true;
                            break;
                        }
                    }
                    i += argc;
                }
            }
            if (!found) {
                err = "widget not found: " + idOrMatch;
                return false;
            }
        }

        std::lock_guard<std::recursive_mutex> clck(cmdMtx);
        SmGui::DrawListElem elemId;
        elemId.type = SmGui::DRAW_LIST_ELEM_TYPE_STRING;
        elemId.str = diffId;
        int size = 0;
        s_cmd_data[size++] = syncRequired;
        size += SmGui::DrawList::storeItem(elemId, &s_cmd_data[size], SERVER_MAX_PACKET_SIZE - size);
        size += SmGui::DrawList::storeItem(diffVal, &s_cmd_data[size], SERVER_MAX_PACKET_SIZE - size);

        if (syncRequired) {
            auto waiter = awaitCommandAck(COMMAND_UI_ACTION);
            sendCommand(COMMAND_UI_ACTION, size);
            if (waiter->await(PROTOCOL_TIMEOUT_MS)) {
                std::lock_guard lck(dlMtx);
                dl.load(r_cmd_data, r_pkt_hdr->size - sizeof(PacketHeader) - sizeof(CommandHeader));
            }
            else {
                err = "timeout awaiting COMMAND_UI_ACTION ack";
                waiter->handled();
                return false;
            }
            waiter->handled();
        }
        else {
            sendCommand(COMMAND_UI_ACTION, size);
        }
        return true;
    }

    void Client::sendPacket(PacketType type, int len) {
        s_pkt_hdr->type = type;
        s_pkt_hdr->size = sizeof(PacketHeader) + len;
        sock->send(sbuffer, s_pkt_hdr->size);
    }

    void Client::sendCommand(Command cmd, int len) {
        s_cmd_hdr->cmd = cmd;
        sendPacket(PACKET_TYPE_COMMAND, sizeof(CommandHeader) + len);
    }

    void Client::sendCommandAck(Command cmd, int len) {
        s_cmd_hdr->cmd = cmd;
        sendPacket(PACKET_TYPE_COMMAND_ACK, sizeof(CommandHeader) + len);
    }

    PacketWaiter* Client::awaitCommandAck(Command cmd) {
        std::lock_guard<std::mutex> wlck(waitersMtx);
        PacketWaiter* waiter = new PacketWaiter;
        commandAckWaiters[waiter] = cmd;
        return waiter;
    }

    void Client::dHandler(dsp::complex_t *data, int count, void *ctx) {
        Client* _this = (Client*)ctx;
        memcpy(_this->output->writeBuf, data, count * sizeof(dsp::complex_t));
        _this->output->swap(count);
    }

    std::shared_ptr<Client> connect(std::string host, uint16_t port, dsp::stream<dsp::complex_t>* out) {
        return std::make_shared<Client>(net::connect(host, port), out);
    }
}
