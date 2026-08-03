/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_storage.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* libretro-common's RFILE is deliberately opaque to cores.  Keeping a
 * bounded, read-only in-memory implementation here lets a linked core use
 * BIOS, database, cue and sidecar files without pulling a POSIX VFS into
 * NuttX.  Cartridge bytes supplied through retro_game_info take the same
 * path and do not need a second copy. */
#define SF2000_FILE_MAX_BYTES (8u * 1024u * 1024u)
#define SF2000_VFS_SEEK_START 0
#define SF2000_VFS_SEEK_CURRENT 1
#define SF2000_VFS_SEEK_END 2

typedef struct sf2000_prosystem_rfile RFILE;

struct sf2000_prosystem_rfile
{
  uint8_t *data;
  size_t size;
  size_t position;
  int error;
};

void filestream_vfs_init(const void *vfs)
{
  (void)vfs;
}

RFILE *filestream_open(const char *path, unsigned int mode,
                       unsigned int hints)
{
  RFILE *stream;
  size_t size;

  (void)mode;
  (void)hints;
  if (path == NULL)
    {
      return NULL;
    }

  stream = calloc(1u, sizeof(*stream));
  if (stream == NULL)
    {
      return NULL;
    }
  stream->data = malloc(SF2000_FILE_MAX_BYTES);
  if (stream->data == NULL ||
      sf2000_storage_read_file(path, stream->data, SF2000_FILE_MAX_BYTES,
                               &size) != 0)
    {
      free(stream->data);
      free(stream);
      return NULL;
    }
  stream->size = size;
  return stream;
}

int64_t filestream_get_size(RFILE *stream)
{
  return stream != NULL ? (int64_t)stream->size : -1;
}

int64_t filestream_tell(RFILE *stream)
{
  return stream != NULL ? (int64_t)stream->position : -1;
}

int64_t filestream_seek(RFILE *stream, int64_t offset, int origin)
{
  int64_t base;
  int64_t target;

  if (stream == NULL)
    {
      return -1;
    }
  base = origin == SF2000_VFS_SEEK_START ? 0 :
         origin == SF2000_VFS_SEEK_CURRENT ? (int64_t)stream->position :
         origin == SF2000_VFS_SEEK_END ? (int64_t)stream->size : -1;
  if (base < 0)
    {
      stream->error = 1;
      return -1;
    }
  target = base + offset;
  if (target < 0 || (uint64_t)target > stream->size)
    {
      stream->error = 1;
      return -1;
    }
  stream->position = (size_t)target;
  return target;
}

void filestream_rewind(RFILE *stream)
{
  (void)filestream_seek(stream, 0, SF2000_VFS_SEEK_START);
}

int64_t filestream_read(RFILE *stream, void *buffer, int64_t length)
{
  size_t bytes;

  if (stream == NULL || buffer == NULL || length < 0)
    {
      return -1;
    }
  bytes = (size_t)length;
  if (bytes > stream->size - stream->position)
    {
      bytes = stream->size - stream->position;
    }
  memcpy(buffer, stream->data + stream->position, bytes);
  stream->position += bytes;
  return (int64_t)bytes;
}

int64_t rfread(void *buffer, size_t element_size, size_t element_count,
               RFILE *stream)
{
  size_t bytes;
  int64_t result;

  if (element_size == 0 || element_count > (size_t)-1 / element_size)
    {
      return 0;
    }
  bytes = element_size * element_count;
  result = filestream_read(stream, buffer, (int64_t)bytes);
  return result > 0 ? result / (int64_t)element_size : 0;
}

int filestream_getc(RFILE *stream)
{
  uint8_t value;

  return filestream_read(stream, &value, 1) == 1 ? value : -1;
}

int64_t filestream_write(RFILE *stream, const void *buffer, int64_t length)
{
  (void)stream;
  (void)buffer;
  (void)length;
  return -1;
}

int filestream_error(RFILE *stream)
{
  return stream == NULL || stream->error;
}

int filestream_eof(RFILE *stream)
{
  return stream == NULL || stream->position >= stream->size;
}

int filestream_close(RFILE *stream)
{
  if (stream != NULL)
    {
      free(stream->data);
      free(stream);
    }
  return 0;
}

int64_t filestream_read_file(const char *path, void **buffer,
                             int64_t *length)
{
  RFILE *stream;
  uint8_t *data;
  int64_t size;

  if (buffer == NULL || length == NULL)
    {
      return -1;
    }
  *buffer = NULL;
  *length = 0;
  stream = filestream_open(path, 0u, 0u);
  if (stream == NULL)
    {
      return -1;
    }
  data = stream->data;
  size = (int64_t)stream->size;
  stream->data = NULL;
  (void)filestream_close(stream);
  *buffer = data;
  *length = size;
  return size;
}

/* ProSystem's historical source uses these stdio-shaped aliases directly. */
RFILE *rfopen(const char *path, const char *mode)
{
  (void)mode;
  return filestream_open(path, 0u, 0u);
}

int rfclose(RFILE *stream)
{
  return filestream_close(stream);
}

int64_t rftell(RFILE *stream)
{
  return filestream_tell(stream);
}

int64_t rfseek(RFILE *stream, int64_t offset, int origin)
{
  return filestream_seek(stream, offset, origin);
}
