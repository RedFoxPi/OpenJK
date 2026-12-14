/*
===========================================================================
Copyright (C) 2013 - 2015, OpenJK contributors

This file is part of the OpenJK source code.

OpenJK is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License version 2 as
published by the Free Software Foundation.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, see <http://www.gnu.org/licenses/>.
===========================================================================
*/

// Included first by every "G2 core" translation unit in this directory - the
// files that compile rd-vanilla's own Ghoul2 sources (G2_*.cpp, tr_ghoul2.cpp,
// tr_model.cpp) unmodified into rd-vulkan. See rd-vulkan/README.md, "The
// vanilla Ghoul2 core".
//
// Those sources also define a handful of renderer-level entry points that
// rd-vulkan has its own versions of (model registration for .md3/brush
// models, level-load bookkeeping, tags/bounds). Inside the core they keep
// their vanilla meaning - e.g. G2API_InitGhoul2Model's call to
// RE_RegisterModel lands in the core's own .glm/.gla registry - but they are
// renamed so they don't collide with rd-vulkan's at link time. rd-vulkan's
// versions forward to the G2Core_* ones where vanilla behaviour is needed.
#pragma once

#define RE_RegisterModel					G2Core_RE_RegisterModel
#define R_ModelBounds						G2Core_R_ModelBounds
#define R_LerpTag							G2Core_R_LerpTag
#define RE_BeginRegistration				G2Core_RE_BeginRegistration
#define RE_RegisterMedia_GetLevel			G2Core_RE_RegisterMedia_GetLevel
#define RE_RegisterMedia_LevelLoadBegin		G2Core_RE_RegisterMedia_LevelLoadBegin
#define RE_RegisterMedia_LevelLoadEnd		G2Core_RE_RegisterMedia_LevelLoadEnd
#define RE_RegisterModels_LevelLoadEnd		G2Core_RE_RegisterModels_LevelLoadEnd
