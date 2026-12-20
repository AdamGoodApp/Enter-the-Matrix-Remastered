// stb_image (PNG decode for texture replacements) and stb_image_write (texture dumps) on Apple, where WIC is missing
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include <stb_image.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
