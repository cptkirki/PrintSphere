#include "printsphere/i18n.hpp"

#include <cstring>

#include "sdkconfig.h"

namespace printsphere {

namespace {

struct Translation {
  const char* en;
  const char* local;
};

#if defined(CONFIG_PRINTSPHERE_LANG_PT_BR)

// Brazilian Portuguese (pt-BR).
// Keep translations short: most labels sit on a 466 px round display.
constexpr Translation kTable[] = {
    // Status ring label (lifecycle / ui_status tokens, shown lowercase).
    {"setup", "configurar"},
    {"syncing", "sincronizando"},
    {"loading", "carregando"},
    {"unloading", "descarregando"},
    {"failed", "falhou"},
    {"booting", "iniciando"},
    {"ready", "pronta"},
    {"preparing", "preparando"},
    {"printing", "imprimindo"},
    {"paused", "pausada"},
    {"done", "concluída"},
    {"idle", "ociosa"},
    {"waiting...", "aguardando..."},
    {"offline", "offline"},
    {"downloading", "baixando"},
    {"preheating", "aquecendo"},
    {"clean nozzle", "limpando bico"},
    {"bed level", "nivelando mesa"},
    {"cooling", "resfriando"},
    {"stopped", "parada"},

    // Stage names.
    {"Status", "Status"},
    {"Model Download", "Baixando modelo"},
    {"Printing", "Imprimindo"},
    {"Preparing", "Preparando"},
    {"Paused", "Pausada"},
    {"Finished", "Concluída"},
    {"Idle", "Ociosa"},
    {"Offline", "Offline"},
    {"Failed", "Falhou"},
    {"Stopped", "Parada"},
    {"Starting up", "Iniciando"},

    // Connection stages (titlecased tokens from status_resolver).
    {"Boot", "Iniciando"},
    {"Wifi", "Wi-Fi"},
    {"Mqtt", "MQTT"},
    {"Cloud", "Nuvem"},
    {"Cloud Online", "Nuvem online"},
    {"Connected", "Conectada"},
    {"Setup", "Configurar"},
    {"Ready", "Pronta"},
    {"Waiting for Wi-Fi IP", "Aguardando IP do Wi-Fi"},
    {"Connecting to local Bambu MQTT", "Conectando ao MQTT local da Bambu"},
    {"Waiting for network time (NTP)", "Aguardando hora da rede (NTP)"},

    // Bambu print stages (stg_cur, titlecased).
    {"Absolute Accuracy Calibration", "Calibrando precisão absoluta"},
    {"Auto Bed Leveling", "Nivelando mesa"},
    {"Bed Level High Temperature", "Nivelando mesa (alta temp.)"},
    {"Calibrate Birdeye Camera", "Calibrando câmera Birdseye"},
    {"Calibrate Nozzle Offset", "Calibrando offset do bico"},
    {"Calibrating Blade Holder Position", "Calibrando suporte da lâmina"},
    {"Calibrating Camera Offset", "Calibrando offset da câmera"},
    {"Calibrating Cutter Model Offset", "Calibrando offset do cortador"},
    {"Calibrating Detection Nozzle Clumping", "Calibrando detecção de bico sujo"},
    {"Calibrating Extrusion", "Calibrando extrusão"},
    {"Calibrating Extrusion Flow", "Calibrando fluxo de extrusão"},
    {"Calibrating Live View Camera", "Calibrando câmera"},
    {"Calibrating Micro Lidar", "Calibrando Micro Lidar"},
    {"Calibrating Motor Noise", "Calibrando ruído do motor"},
    {"Changing Filament", "Trocando filamento"},
    {"Check Absolute Accuracy After Calibration", "Verificando precisão"},
    {"Check Absolute Accuracy Before Calibration", "Verificando precisão"},
    {"Check Birdeye Camera Position", "Verificando câmera Birdseye"},
    {"Check Door And Cover", "Verificando porta e tampa"},
    {"Check Material", "Verificando material"},
    {"Check Material Position", "Verificando posição do material"},
    {"Check Plaform", "Verificando plataforma"},
    {"Check Quick Release", "Verificando trava rápida"},
    {"Checking Extruder Temperature", "Verificando temp. do extrusor"},
    {"Cleaning Nozzle Tip", "Limpando ponta do bico"},
    {"Cooling Chamber", "Resfriando câmara"},
    {"Filament Loading", "Carregando filamento"},
    {"Filament Unloading", "Descarregando filamento"},
    {"Heatbed Preheating", "Pré-aquecendo mesa"},
    {"Heated Bedcooling", "Resfriando mesa"},
    {"Heating Chamber", "Aquecendo câmara"},
    {"Heating Hotend", "Aquecendo hotend"},
    {"Homing Blade Holder", "Referenciando lâmina"},
    {"Homing Toolhead", "Referenciando cabeçote"},
    {"Hotend Pick Place Test", "Testando troca de hotend"},
    {"Identifying Build Plate Type", "Identificando a placa"},
    {"Inspecting First Layer", "Inspecionando 1ª camada"},
    {"Laser Calibration", "Calibrando laser"},
    {"Measuring Surface", "Medindo superfície"},
    {"Motor Noise Showoff", "Teste de ruído do motor"},
    {"Paused Ams Lost", "Pausada: AMS perdido"},
    {"Paused Chamber Temperature Control Error", "Pausada: erro temp. da câmara"},
    {"Paused Cutter Error", "Pausada: erro no cortador"},
    {"Paused Filament Runout", "Pausada: filamento acabou"},
    {"Paused First Layer Error", "Pausada: erro na 1ª camada"},
    {"Paused Front Cover Falling", "Pausada: tampa frontal caiu"},
    {"Paused Heat Bed Temperature Malfunction", "Pausada: falha temp. da mesa"},
    {"Paused Low Fan Speed Heat Break", "Pausada: ventoinha lenta"},
    {"Paused Nozzle Clog", "Pausada: bico entupido"},
    {"Paused Nozzle Filament Covered Detected", "Pausada: bico coberto"},
    {"Paused Nozzle Temperature Malfunction", "Pausada: falha temp. do bico"},
    {"Paused Skipped Step", "Pausada: perda de passo"},
    {"Paused User", "Pausada pelo usuário"},
    {"Paused User Gcode", "Pausada pelo G-code"},
    {"Preparing Ams", "Preparando AMS"},
    {"Preparing Hotend", "Preparando hotend"},
    {"Print Calibration Lines", "Imprimindo linhas de calibração"},
    {"Purifying Chamber Air", "Purificando ar da câmara"},
    {"Scanning Bed Surface", "Escaneando a mesa"},
    {"Sweeping Xy Mech Mode", "Varredura mecânica XY"},
    {"Thermal Preconditioning", "Pré-condicionamento térmico"},
    {"Waiting Chamber Temperature Equalize", "Aguardando temp. da câmara"},
    {"Waiting For Heatbed Temperature", "Aguardando temp. da mesa"},

    // Dashboard.
    {"Done", "Pronto"},
    {"Waiting for printer data", "Aguardando dados da impressora"},
    {"Layer: %u / %u", "Camada: %u / %u"},
    {"Layer: %u / --", "Camada: %u / --"},
    {"Layer: -- / --", "Camada: -- / --"},
    {"Other nozzle", "Outro bico"},
    {"Chamber", "Câmara"},
    {"Unknown", "Desconhecido"},
    {"No local IP", "Sem IP local"},
    {"Printers", "Impressoras"},
    {"No printers configured.\nUse the web portal to add printers.",
     "Nenhuma impressora configurada.\nUse o portal web para adicionar."},

    // AMS.
    {"No AMS connected", "Nenhum AMS conectado"},
    {"Empty", "Vazio"},

    // Cover preview page.
    {"Loading cloud cover", "Carregando capa da nuvem"},
    {"Set up printer", "Configure a impressora"},
    {"Printer offline", "Impressora offline"},
    {"Connecting to cloud", "Conectando à nuvem"},
    {"Preparing cover", "Preparando capa"},
    {"Last print done", "Última impressão concluída"},
    {"Cover unavailable", "Capa indisponível"},
    {"No active print", "Nenhuma impressão ativa"},
    {"No cover image yet", "Ainda sem imagem de capa"},

    // Camera page.
    {"Camera offline", "Câmera offline"},
    {"Tap for new image", "Toque para nova imagem"},
    {"Auto-refresh every 2s", "Atualiza a cada 2s"},
    {"Camera unavailable in cloud-only mode", "Câmera indisponível no modo só nuvem"},
    {"Local camera not configured", "Câmera local não configurada"},
    {"Camera unavailable on this model", "Câmera indisponível neste modelo"},
    {"RTSP live view disabled on printer", "Vídeo RTSP desativado na impressora"},
    {"RTSP live view not supported yet on this model",
     "Vídeo RTSP ainda não suportado neste modelo"},
    {"Enable Developer Mode for RTSP live view",
     "Ative o Modo Desenvolvedor para vídeo RTSP"},

    // Setup / Web Config hints.
    {"Open ", "Abra "},
    {"Open the portal on your Wi-Fi IP", "Abra o portal no IP do Wi-Fi"},
    {"Web Config open", "Web Config aberto"},
    {"Web Config PIN active on the display", "PIN do Web Config ativo na tela"},
    {"Enter the PIN shown on the display", "Digite o PIN mostrado na tela"},
    {"WEB CONFIG PIN", "PIN DO WEB CONFIG"},
    {"Valid for ", "Válido por "},
    {". Enter it in the browser.", ". Digite no navegador."},
    {"Web Config unlocked for ", "Web Config liberado por "},
    {" | Hold for PIN", " | Segure para PIN"},
    {"Hold for PIN", "Segure para PIN"},

    // Connection / cloud details.
    {"Waiting for Wi-Fi", "Aguardando Wi-Fi"},
    {"Waiting for Wi-Fi for Bambu Cloud", "Aguardando Wi-Fi para a Bambu Cloud"},
    {"Restored Bambu Cloud session", "Sessão da Bambu Cloud restaurada"},
    {"Bambu Cloud session is ready.", "Sessão da Bambu Cloud pronta."},
    {"Cloud login queued", "Login na nuvem na fila"},
    {"Cloud path ready", "Nuvem pronta"},
    {"Cloud login not configured", "Login na nuvem não configurado"},
    {"Need printer host, serial and access code",
     "Informe host, serial e código de acesso"},
    {"Configure cloud or local printer access",
     "Configure acesso via nuvem ou rede local"},
    {"Bambu Cloud verification code incorrect", "Código de verificação incorreto"},
    {"Bambu Cloud verification code expired; new code requested",
     "Código expirou; novo código solicitado"},
    {"2FA code rejected; enter a fresh code", "Código 2FA recusado; digite um novo"},

    // Print commands.
    {"Command not sent", "Comando não enviado"},
    {"Command queued", "Comando na fila"},
    {"Printer or job changed", "Impressora ou trabalho mudou"},
    {"Waiting for printer acknowledgement", "Aguardando confirmação da impressora"},
    {"Printer accepted command", "Impressora aceitou o comando"},
    {"Printer rejected command", "Impressora recusou o comando"},
    {"Command could not be delivered", "Comando não pôde ser entregue"},
    {"Connection changed, check printer", "Conexão mudou, verifique a impressora"},
    {"Command expired", "Comando expirou"},
    {"No printer acknowledgement, check printer", "Sem confirmação, verifique a impressora"},
};

#define PRINTSPHERE_I18N_HAS_TABLE 1

#endif

}  // namespace

const char* tr(const char* english) {
#if defined(PRINTSPHERE_I18N_HAS_TABLE)
  if (english == nullptr || english[0] == '\0') {
    return english;
  }
  for (const auto& entry : kTable) {
    if (std::strcmp(entry.en, english) == 0) {
      return entry.local;
    }
  }
#endif
  return english;
}

std::string tr(const std::string& english) {
#if defined(PRINTSPHERE_I18N_HAS_TABLE)
  const char* translated = tr(english.c_str());
  if (translated != english.c_str()) {
    return std::string(translated);
  }
#endif
  return english;
}

bool i18n_active() {
#if defined(PRINTSPHERE_I18N_HAS_TABLE)
  return true;
#else
  return false;
#endif
}

}  // namespace printsphere
