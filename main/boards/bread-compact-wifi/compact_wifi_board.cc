#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "lamp_controller.h"
#include "led/single_led.h"
#include "assets/lang_config.h"

#include <esp_log.h>
#include <driver/i2c_master.h>
#include <driver/gpio.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_http_server.h>
#include <esp_netif.h>
#include <cstring>
#include <algorithm>

#ifdef SH1106
#include <esp_lcd_panel_sh1106.h>
#endif

#define TAG "CompactWifiBoard"

#define MOTOR_L_FWD GPIO_NUM_1
#define MOTOR_L_BWD GPIO_NUM_2
#define MOTOR_R_FWD GPIO_NUM_17
#define MOTOR_R_BWD GPIO_NUM_18

static void InitMotors() {
    gpio_config_t io_conf = {};
    io_conf.pin_bit_mask = (1ULL << MOTOR_L_FWD) | (1ULL << MOTOR_L_BWD) |
                           (1ULL << MOTOR_R_FWD) | (1ULL << MOTOR_R_BWD);
    io_conf.mode = GPIO_MODE_OUTPUT;
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io_conf);
}

static void SetMotorState(int lf, int lb, int rf, int rb) {
    gpio_set_level(MOTOR_L_FWD, lf);
    gpio_set_level(MOTOR_L_BWD, lb);
    gpio_set_level(MOTOR_R_FWD, rf);
    gpio_set_level(MOTOR_R_BWD, rb);
}

static std::string GetRobotIP() {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) {
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
            char buf[32];
            snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip_info.ip));
            return std::string(buf);
        }
    }
    return "192.168.4.1";
}

static const char* CONTROL_HTML = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Yamen Robot Control</title>
<style>
body{font-family:sans-serif;background:#111;color:#fff;text-align:center;margin:0;padding:15px}
.card{background:#1e1e1e;border-radius:15px;padding:15px;margin:10px auto;max-width:420px}
.grid{display:grid;grid-template-columns:repeat(3,1fr);gap:10px;max-width:260px;margin:15px auto}
button{background:#007bff;color:#fff;border:none;border-radius:12px;padding:18px;font-size:18px;font-weight:bold;cursor:pointer}
.stop{background:#dc3545}
.emo{background:#28a745;padding:10px;font-size:14px;margin:4px}
#status{background:#000;padding:10px;border-radius:8px;color:#0f0;font-size:15px;min-height:25px}
</style></head><body>
<h2>Yamen Robot Control Panel</h2>
<div class="card"><h3>Status</h3><div id="status">Connected</div></div>
<div class="card"><h3>Movement</h3>
<div class="grid">
<div></div><button onclick="cmd('fwd')">Forward</button><div></div>
<button onclick="cmd('left')">Left</button><button class="stop" onclick="cmd('stop')">STOP</button><button onclick="cmd('right')">Right</button>
<div></div><button onclick="cmd('bwd')">Backward</button><div></div>
</div></div>
<div class="card"><h3>Voice Chat Controls</h3>
<button class="emo" style="background:#17a2b8" onclick="cmd('listen')">Start Listening</button>
<button class="emo" style="background:#6c757d" onclick="cmd('stop_listen')">Stop Listening</button>
<button class="emo" style="background:#6f42c1" onclick="cmd('toggle_chat')">Toggle Chat</button>
</div>
<div class="card"><h3>Emotions and Volume</h3>
<button class="emo" onclick="cmd('happy')">Happy</button>
<button class="emo" onclick="cmd('angry')">Angry</button>
<button class="emo" onclick="cmd('surprised')">Surprised</button>
<button class="emo" onclick="cmd('sleepy')">Sleepy</button><br><br>
<button class="emo" style="background:#ff9800" onclick="cmd('volup')">Vol +</button>
<button class="emo" style="background:#ff9800" onclick="cmd('voldown')">Vol -</button>
</div>
<script>
function cmd(c){fetch('/cmd?c='+c).then(r=>r.text()).then(t=>document.getElementById('status').innerText=t);}
</script></body></html>
)rawliteral";

static esp_err_t root_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, CONTROL_HTML, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t cmd_handler(httpd_req_t *req) {
    char query[64];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char c[32];
        if (httpd_query_key_value(query, "c", c, sizeof(c)) == ESP_OK) {
            auto& board = Board::GetInstance();
            if (strcmp(c, "fwd") == 0) SetMotorState(1, 0, 1, 0);
            else if (strcmp(c, "bwd") == 0) SetMotorState(0, 1, 0, 1);
            else if (strcmp(c, "left") == 0) SetMotorState(0, 1, 1, 0);
            else if (strcmp(c, "right") == 0) SetMotorState(1, 0, 0, 1);
            else if (strcmp(c, "stop") == 0) SetMotorState(0, 0, 0, 0);
            else if (strcmp(c, "happy") == 0 || strcmp(c, "angry") == 0 || strcmp(c, "surprised") == 0 || strcmp(c, "sleepy") == 0) {
                board.GetDisplay()->SetEmotion(c);
            } else if (strcmp(c, "volup") == 0) {
                auto codec = board.GetAudioCodec();
                int v = std::min(100, codec->output_volume() + 15);
                codec->SetOutputVolume(v);
            } else if (strcmp(c, "voldown") == 0) {
                auto codec = board.GetAudioCodec();
                int v = std::max(0, codec->output_volume() - 15);
                codec->SetOutputVolume(v);
            } else if (strcmp(c, "listen") == 0) {
                Application::GetInstance().StartListening();
            } else if (strcmp(c, "stop_listen") == 0) {
                Application::GetInstance().StopListening();
            } else if (strcmp(c, "toggle_chat") == 0) {
                Application::GetInstance().ToggleChatState();
            }
            std::string resp = "Executed: " + std::string(c);
            httpd_resp_send(req, resp.c_str(), HTTPD_RESP_USE_STRLEN);
            return ESP_OK;
        }
    }
    httpd_resp_send(req, "OK", 2);
    return ESP_OK;
}

static void StartWebControlServer() {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t root = { .uri = "/", .method = HTTP_GET, .handler = root_handler, .user_ctx = NULL };
        httpd_uri_t cmd = { .uri = "/cmd", .method = HTTP_GET, .handler = cmd_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &root);
        httpd_register_uri_handler(server, &cmd);
    }
}
class CompactWifiBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t display_i2c_bus_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    Button boot_button_;
    Button touch_button_;
    Button volume_up_button_;
    Button volume_down_button_;

    void InitializeDisplayI2c() {
        i2c_master_bus_config_t bus_config = {
            .i2c_port = (i2c_port_t)0,
            .sda_io_num = DISPLAY_SDA_PIN,
            .scl_io_num = DISPLAY_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &display_i2c_bus_));
    }

    void InitializeSsd1306Display() {
        esp_lcd_panel_io_i2c_config_t io_config = {};
        io_config.dev_addr = 0x3C;
        io_config.control_phase_bytes = 1;
        io_config.scl_speed_hz = 400 * 1000;
        io_config.dc_bit_offset = 6;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(display_i2c_bus_, &io_config, &panel_io_));

        ESP_LOGI(TAG, "Install SSD1306 driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.bits_per_pixel = 1;

        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = static_cast<uint8_t>(DISPLAY_HEIGHT),
        };
        panel_config.vendor_config = &ssd1306_config;

#ifdef SH1106
        ESP_ERROR_CHECK(esp_lcd_new_panel_sh1106(panel_io_, &panel_config, &panel_));
#else
        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_));
#endif
        ESP_LOGI(TAG, "SSD1306 driver installed");

        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize display");
            display_ = new NoDisplay();
            return;
        }
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, false));

        ESP_LOGI(TAG, "Turning display on");
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

        touch_button_.OnPressDown([this]() {
            Application::GetInstance().StartListening();
        });

        touch_button_.OnPressUp([this]() {
            Application::GetInstance().StopListening();
        });

        volume_up_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) {
                volume = 100;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_up_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(100);
            GetDisplay()->ShowNotification(Lang::Strings::MAX_VOLUME);
        });

        volume_down_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) {
                volume = 0;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_down_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED);
        });
    }

    void InitializeTools() {
        static LampController lamp(LAMP_GPIO);
        auto& mcp = McpServer::GetInstance();

        mcp.AddTool("robot.move", "Move robot motors: forward, backward, left, right, stop",
            PropertyList({Property("direction", kPropertyTypeString)}),
            [](const PropertyList& props) -> ReturnValue {
                std::string dir = props["direction"].value<std::string>();
                if (dir == "forward") SetMotorState(1, 0, 1, 0);
                else if (dir == "backward") SetMotorState(0, 1, 0, 1);
                else if (dir == "left") SetMotorState(0, 1, 1, 0);
                else if (dir == "right") SetMotorState(1, 0, 0, 1);
                else SetMotorState(0, 0, 0, 0);
                return "Robot moved: " + dir;
            });

        mcp.AddTool("robot.open_settings", "Show robot control panel web URL on screen",
            PropertyList(),
            [this](const PropertyList& props) -> ReturnValue {
                static bool started = false;
                if (!started) {
                    StartWebControlServer();
                    started = true;
                }
                std::string url = "http://" + GetRobotIP();
                GetDisplay()->ShowNotification(url);
                return "Control panel URL shown on screen: " + url;
            });
    }

public:
    CompactWifiBoard() :
        boot_button_(BOOT_BUTTON_GPIO),
        touch_button_(TOUCH_BUTTON_GPIO),
        volume_up_button_(VOLUME_UP_BUTTON_GPIO),
        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        InitMotors();
        InitializeDisplayI2c();
        InitializeSsd1306Display();
        InitializeButtons();
        InitializeTools();
    }

    virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
#else
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
#endif
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
};

DECLARE_BOARD(CompactWifiBoard);
