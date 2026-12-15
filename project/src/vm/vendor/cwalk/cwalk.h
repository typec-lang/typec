/**
 * cwalk — cross-platform path manipulation library (vendored, stateless fork)
 *
 * Original: https://github.com/likle/cwalk (MIT license)
 * Modified: removed global mutable path_style; style is now a compile-time
 *           constant selected via #ifdef _WIN32.  Removed cwk_path_set_style,
 *           cwk_path_get_style, and cwk_path_guess_style.
 */
#pragma once

#ifndef CWK_LIBRARY_H
#define CWK_LIBRARY_H

#include <stdbool.h>
#include <stddef.h>

/* ---------- compile-time path style ---------- */
enum cwk_path_style
{
  CWK_STYLE_WINDOWS,
  CWK_STYLE_UNIX
};

#if defined(_WIN32) || defined(__CYGWIN__)
#define CWK_PATH_STYLE CWK_STYLE_WINDOWS
#else
#define CWK_PATH_STYLE CWK_STYLE_UNIX
#endif

/* ---------- segment types ---------- */
struct cwk_segment
{
  const char *path;
  const char *segments;
  const char *begin;
  const char *end;
  size_t size;
};

enum cwk_segment_type
{
  CWK_NORMAL,
  CWK_CURRENT,
  CWK_BACK
};

/* ---------- public API ---------- */

size_t cwk_path_get_absolute(const char *base, const char *path,
  char *buffer, size_t buffer_size);

size_t cwk_path_get_relative(const char *base_directory,
  const char *path, char *buffer, size_t buffer_size);

size_t cwk_path_join(const char *path_a, const char *path_b,
  char *buffer, size_t buffer_size);

size_t cwk_path_join_multiple(const char **paths, char *buffer,
  size_t buffer_size);

void cwk_path_get_root(const char *path, size_t *length);

size_t cwk_path_change_root(const char *path, const char *new_root,
  char *buffer, size_t buffer_size);

bool cwk_path_is_absolute(const char *path);
bool cwk_path_is_relative(const char *path);

void cwk_path_get_basename(const char *path, const char **basename,
  size_t *length);

size_t cwk_path_change_basename(const char *path,
  const char *new_basename, char *buffer, size_t buffer_size);

void cwk_path_get_dirname(const char *path, size_t *length);

bool cwk_path_get_extension(const char *path, const char **extension,
  size_t *length);

bool cwk_path_has_extension(const char *path);

size_t cwk_path_change_extension(const char *path,
  const char *new_extension, char *buffer, size_t buffer_size);

size_t cwk_path_normalize(const char *path, char *buffer,
  size_t buffer_size);

size_t cwk_path_get_intersection(const char *path_base,
  const char *path_other);

bool cwk_path_get_first_segment(const char *path,
  struct cwk_segment *segment);

bool cwk_path_get_last_segment(const char *path,
  struct cwk_segment *segment);

bool cwk_path_get_next_segment(struct cwk_segment *segment);
bool cwk_path_get_previous_segment(struct cwk_segment *segment);

enum cwk_segment_type cwk_path_get_segment_type(
  const struct cwk_segment *segment);

size_t cwk_path_change_segment(struct cwk_segment *segment,
  const char *value, char *buffer, size_t buffer_size);

bool cwk_path_is_separator(const char *str);

#endif /* CWK_LIBRARY_H */
