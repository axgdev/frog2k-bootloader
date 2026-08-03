/* SPDX-License-Identifier: ISC */
/* The ASD container is the SF2000 bootloader's LCFG image format. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IMAGE_START 0x1000
#define LCFG_HEADER_SIZE 0x200
#define LCFG_SIZE_OFF 0x184
#define LCFG_CRC_OFF 0x18c

static uint32_t crc32_mpeg2(const uint8_t *buf, size_t size)
{
  uint32_t table[256];
  uint32_t crc;
  size_t i;
  int bit;

  for (i = 0; i < 256; i++)
    {
      crc = (uint32_t)i << 24;
      for (bit = 0; bit < 8; bit++)
        {
          crc = (crc & (1u << 31)) != 0 ?
            (crc << 1) ^ 0x04c11db7u : crc << 1;
        }

      table[i] = crc;
    }

  crc = 0xffffffffu;
  for (i = 0; i < size; i++)
    {
      crc = (crc << 8) ^ table[(crc >> 24) ^ buf[i]];
    }

  return crc;
}

static uint32_t read_le32(const uint8_t *buf)
{
  return (uint32_t)buf[0] |
    ((uint32_t)buf[1] << 8) |
    ((uint32_t)buf[2] << 16) |
    ((uint32_t)buf[3] << 24);
}

static void write_le32(uint8_t *buf, uint32_t value)
{
  buf[0] = value & 0xffu;
  buf[1] = (value >> 8) & 0xffu;
  buf[2] = (value >> 16) & 0xffu;
  buf[3] = (value >> 24) & 0xffu;
}

static int read_file(const char *path, uint8_t **data, size_t *size)
{
  FILE *file;
  long end;
  uint8_t *buffer;

  file = fopen(path, "rb");
  if (file == NULL || fseek(file, 0, SEEK_END) != 0)
    {
      fprintf(stderr, "cannot open or seek %s\n", path);
      if (file != NULL)
        {
          fclose(file);
        }

      return -1;
    }

  end = ftell(file);
  if (end < 0 || fseek(file, 0, SEEK_SET) != 0)
    {
      fprintf(stderr, "cannot determine size of %s\n", path);
      fclose(file);
      return -1;
    }

  buffer = malloc((size_t)end);
  if (buffer == NULL && end != 0)
    {
      fprintf(stderr, "out of memory reading %s\n", path);
      fclose(file);
      return -1;
    }

  if (fread(buffer, 1, (size_t)end, file) != (size_t)end)
    {
      fprintf(stderr, "cannot read %s\n", path);
      free(buffer);
      fclose(file);
      return -1;
    }

  fclose(file);
  *data = buffer;
  *size = (size_t)end;
  return 0;
}

static int check_file(const char *path)
{
  uint8_t *data;
  size_t size;
  size_t payload_size;
  uint32_t expected_size;
  uint32_t expected_crc;
  uint32_t actual_crc;
  int result = EXIT_FAILURE;

  if (read_file(path, &data, &size) != 0)
    {
      return EXIT_FAILURE;
    }

  if (size < IMAGE_START || memcmp(data, "LCFG", 4) != 0)
    {
      fprintf(stderr, "%s: invalid LCFG image\n", path);
      goto done;
    }

  payload_size = size - LCFG_HEADER_SIZE;
  expected_size = read_le32(data + LCFG_SIZE_OFF);
  if (expected_size != payload_size)
    {
      fprintf(stderr, "%s: payload size mismatch\n", path);
      goto done;
    }

  expected_crc = read_le32(data + LCFG_CRC_OFF);
  actual_crc = crc32_mpeg2(data + LCFG_HEADER_SIZE, payload_size);
  if (expected_crc != actual_crc)
    {
      fprintf(stderr, "%s: CRC mismatch: header=0x%08x actual=0x%08x\n",
              path, expected_crc, actual_crc);
      goto done;
    }

  printf("%s: OK size=%zu payload=%zu crc=0x%08x\n",
         path, size, payload_size, actual_crc);
  result = EXIT_SUCCESS;

done:
  free(data);
  return result;
}

static int pack_file(const char *input_path, const char *output_path)
{
  uint8_t *input;
  uint8_t *output;
  size_t input_size;
  size_t output_size;
  size_t payload_size;
  uint32_t crc;
  FILE *file;
  int result = EXIT_FAILURE;

  if (read_file(input_path, &input, &input_size) != 0)
    {
      return EXIT_FAILURE;
    }

  output_size = IMAGE_START + input_size;
  payload_size = output_size - LCFG_HEADER_SIZE;
  output = calloc(1, output_size);
  if (output == NULL)
    {
      fprintf(stderr, "out of memory building %s\n", output_path);
      free(input);
      return EXIT_FAILURE;
    }

  memcpy(output + IMAGE_START, input, input_size);
  memcpy(output, "LCFG", 4);
  write_le32(output + LCFG_SIZE_OFF, (uint32_t)payload_size);
  crc = crc32_mpeg2(output + LCFG_HEADER_SIZE, payload_size);
  write_le32(output + LCFG_CRC_OFF, crc);

  file = fopen(output_path, "wb");
  if (file == NULL || fwrite(output, 1, output_size, file) != output_size)
    {
      fprintf(stderr, "cannot write %s\n", output_path);
      if (file != NULL)
        {
          fclose(file);
        }
    }
  else if (fclose(file) == 0)
    {
      result = EXIT_SUCCESS;
    }

  free(output);
  free(input);
  return result;
}

int main(int argc, char **argv)
{
  if (argc == 3 && strcmp(argv[1], "--check") == 0)
    {
      return check_file(argv[2]);
    }

  if (argc == 3)
    {
      return pack_file(argv[1], argv[2]);
    }

  fprintf(stderr, "usage: %s <input.bin> <output.asd>\n", argv[0]);
  fprintf(stderr, "       %s --check <input.asd>\n", argv[0]);
  return EXIT_FAILURE;
}
