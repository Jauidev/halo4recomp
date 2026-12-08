#pragma once
// Xcompiler (Halo 4, FGA fase 1, 2026-12-07): API en C de libfga.so (una librería aparte,
// su port.rs), el motor de generación de fotogramas de FGA (flujo óptico en Vulkan) usado dentro
// del presentador del port. Las estructuras deben coincidir byte a byte con las de port.rs:
// cualquier cambio aquí va también allí (y sube FgaPortVersion).
//
// Por cada pintado del presentador: fga_port_plan (qué se ve), si hace falta esperar al envío
// que pide, fga_port_record (graba en el command buffer del pintado, fuera de una pasada de
// render) y, tras vkQueueSubmit, fga_port_commit. La imagen de salida (tamaño del juego) queda en
// SHADER_READ_ONLY_OPTIMAL y el presentador la pinta en lugar de la salida del juego.

#include <cstdint>
#include <vulkan/vulkan_core.h>

namespace rex::ui::vulkan {

constexpr uint32_t kFgaPortVersion = 1;

struct FgaPortCreateInfo {
  uint32_t size;  // sizeof(FgaPortCreateInfo)
  uint32_t queue_family;
  PFN_vkGetInstanceProcAddr get_instance_proc_addr;
  VkInstance instance;
  VkPhysicalDevice physical_device;
  VkDevice device;
  // Imagen de salida: width x height, out_format, uso de color y de muestreo.
  VkImageView out_view;
  VkFormat out_format;
  uint32_t width;
  uint32_t height;
  // 1: contador REAL / FG / TOTAL dibujado en la imagen.
  uint32_t hud;
  // Nivel 0 info, 1 aviso, 2 error. Puede ser nulo.
  void (*log)(int32_t level, const char* message);
};

struct FgaPortPaint {
  uint64_t now_ns;      // reloj monótono
  uint64_t submission;  // envío del presentador de este pintado
  uint64_t completed;   // último envío del presentador terminado
  uint64_t serial;      // publicación del fotograma más reciente del juego (0 = ninguno)
  VkImage image;        // ese fotograma (width x height, SHADER_READ_ONLY_OPTIMAL)
  VkImageView view;
  uint32_t n;  // pintados por fotograma real (2..4)
  uint32_t reserved;
};

struct FgaPortPlan {
  uint64_t ingest_serial;    // != 0: se copió esa publicación (admitirla tras presentar)
  uint64_t accept_serial;    // != 0: ese real queda en pantalla (aceptarlo tras presentar)
  uint64_t wait_submission;  // != 0: esperar a ese envío antes de fga_port_record
  uint32_t draw;             // 1: fga_port_record escribe la imagen de salida
  uint32_t ready;            // 1: la imagen de salida tiene un fotograma; 2: el real tal cual
                             //    (la imagen del juego de la ultima publicacion copiada)
  uint32_t more;             // 1: quedan fotogramas del par actual (pintar en el siguiente hueco)
  uint32_t generated;        // 1: este pintado muestra un fotograma generado
};

static_assert(sizeof(FgaPortCreateInfo) == 72, "FgaPortCreateInfo distinto del de port.rs");
static_assert(sizeof(FgaPortPaint) == 56, "FgaPortPaint distinto del de port.rs");
static_assert(sizeof(FgaPortPlan) == 40, "FgaPortPlan distinto del de port.rs");

struct FgaPortApi {
  uint32_t (*version)();
  void* (*create)(const FgaPortCreateInfo* info);
  uint32_t (*plan)(void* port, const FgaPortPaint* paint, FgaPortPlan* plan);
  void (*record)(void* port, VkCommandBuffer command_buffer);
  void (*commit)(void* port, uint32_t submitted);
  void (*reset)(void* port);
  void (*destroy)(void* port);
};

}  // namespace rex::ui::vulkan
