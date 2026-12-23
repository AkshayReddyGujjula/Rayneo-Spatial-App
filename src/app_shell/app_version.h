#pragma once

// The one place the app's version number lives. The sidebar, the About card and
// the file properties of "RayNeo Spatial.exe" all read it from here. Raise it
// for every build that replaces an installed copy, so two copies can be told
// apart. Preprocessor only: resources/rayneo_spatial.rc includes this file too.
#define RAYNEO_VERSION_MAJOR 1
#define RAYNEO_VERSION_MINOR 2
#define RAYNEO_VERSION_PATCH 0

#define RAYNEO_VERSION_TEXT_(a, b, c) #a "." #b "." #c
#define RAYNEO_VERSION_TEXT_OF(a, b, c) RAYNEO_VERSION_TEXT_(a, b, c)
#define RAYNEO_VERSION_TEXT \
    RAYNEO_VERSION_TEXT_OF(RAYNEO_VERSION_MAJOR, RAYNEO_VERSION_MINOR, RAYNEO_VERSION_PATCH)
