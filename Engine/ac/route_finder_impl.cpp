//=============================================================================
//
// Adventure Game Studio (AGS)
//
// Copyright (C) 1999-2011 Chris Jones and 2011-2026 various contributors
// The full list of copyright holders can be found in the Copyright.txt
// file, which is part of this source code distribution.
//
// The AGS source code is provided under the Artistic License 2.0.
// A copy of this license can be found in the file License.txt and at
// https://opensource.org/license/artistic-2-0/
//
//=============================================================================
//
// New jump point search (JPS) A* pathfinder by Martin Sedlak.
//
//=============================================================================
#include <algorithm>
#include "platform/platform.h"
#include "ac/route_finder_impl.h"
#include "ac/route_finder_jps.inl"
#include "gfx/bitmap.h"

using namespace AGS::Common;

// #define DEBUG_PATHFINDER

namespace AGS
{
namespace Engine
{

JPSRouteFinder::JPSRouteFinder()
    : nav(*new Navigation())
{
}

JPSRouteFinder::~JPSRouteFinder()
{
    delete &nav;
    delete halfNav;
}

// masks over this many pixels are searched at half size
static const int HalfSizeSearchPixels = 400 * 1000;

void JPSRouteFinder::OnSetWalkableArea()
{
}

void JPSRouteFinder::SyncNavWalkablearea()
{
    // FIXME: this is dumb, but...
    nav.Resize(_walkablearea->GetWidth(), _walkablearea->GetHeight());

    for (int y = 0; y < _walkablearea->GetHeight(); y++)
        nav.SetMapRow(y, _walkablearea->GetScanLine(y));
}

bool JPSRouteFinder::CanSeeFromImpl(int srcx, int srcy, int dstx, int dsty, int *lastcx, int *lastcy)
{
    bool result = false;
    int last_valid_x = srcx, last_valid_y = srcy;
    if ((srcx != dstx) || (srcy != dsty))
    {
        SyncNavWalkablearea();
        result = !nav.TraceLine(srcx, srcy, dstx, dsty, last_valid_x, last_valid_y);
    }
    if (lastcx)
        *lastcx = last_valid_x;
    if (lastcy)
        *lastcy = last_valid_y;
    return result;
}

bool JPSRouteFinder::FindRouteJPS(std::vector<Point> &nav_path, int fromx, int fromy, int destx, int desty)
{
    if (!_walkablearea)
        return false;

    path.clear();
    cpath.clear();

    const int w = _walkablearea->GetWidth(), h = _walkablearea->GetHeight();
    if (AGS_PLATFORM_OS_PSP && w * h > HalfSizeSearchPixels)
    {
        const int w2 = (w + 1) / 2, h2 = (h + 1) / 2;
        halfMap.resize((size_t)w2 * h2);
        for (int y = 0; y < h2; y++)
        {
            const unsigned char *r0 = _walkablearea->GetScanLine(2 * y);
            const unsigned char *r1 = _walkablearea->GetScanLine(std::min(2 * y + 1, h - 1));
            unsigned char *d = &halfMap[(size_t)y * w2];
            for (int x = 0; x < w2; x++)
            {
                const int xb = std::min(2 * x + 1, w - 1);
                const unsigned char a = r0[2 * x] ? r0[2 * x] : (r0[xb] ? r0[xb] : (r1[2 * x] ? r1[2 * x] : r1[xb]));
                d[x] = a;
            }
        }
        if (!halfNav)
            halfNav = new Navigation();
        halfNav->Resize(w2, h2);
        for (int y = 0; y < h2; y++)
            halfNav->SetMapRow(y, &halfMap[(size_t)y * w2]);
        if (halfNav->NavigateRefined(fromx / 2, fromy / 2, destx / 2, desty / 2, path, cpath) == Navigation::NAV_UNREACHABLE)
            return false;
        nav_path.clear();
        for (size_t i = 0; i < cpath.size(); i++)
        {
            int x, y;
            halfNav->UnpackSquare(cpath[i], x, y);
            nav_path.emplace_back(std::min(x * 2, w - 1), std::min(y * 2, h - 1));
        }
        if (!nav_path.empty())
        {
            nav_path.front() = Point(fromx, fromy);
            nav_path.back() = Point(destx, desty);
        }
        return true;
    }

    SyncNavWalkablearea();

    if (nav.NavigateRefined(fromx, fromy, destx, desty, path, cpath) == Navigation::NAV_UNREACHABLE)
        return false;

    nav_path.clear();

    for (size_t i = 0; i < cpath.size(); i++)
    {
        int x, y;
        nav.UnpackSquare(cpath[i], x, y);
        nav_path.emplace_back( x, y );
    }

    return true;
}

bool JPSRouteFinder::FindRouteImpl(std::vector<Point> &nav_path, int srcx, int srcy, int dstx, int dsty,
    bool exact_dest, bool ignore_walls)
{
    nav_path.clear();

    if (ignore_walls || CanSeeFromImpl(srcx, srcy, dstx, dsty))
    {
        nav_path.emplace_back( srcx, srcy );
        nav_path.emplace_back( dstx, dsty );
    }
    else
    {
        if ((exact_dest) && (_walkablearea->GetPixel(dstx, dsty) == 0))
            return false; // clicked on a wall

        FindRouteJPS(nav_path, srcx, srcy, dstx, dsty);
    }

    if (nav_path.empty())
        return false;

    // Ensure it has at least 2 points (start-end), necessary for the move algorithm
    if (nav_path.size() == 1)
        nav_path.push_back(nav_path[0]);

#ifdef DEBUG_PATHFINDER
    AGS::Common::Debug::Printf("Route from %d,%d to %d,%d - %zu stages", srcx,srcy,xx,yy,nav_path.size());
#endif
    return true;
}

} // namespace Engine
} // namespace AGS
