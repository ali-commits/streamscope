#pragma once

#include <X11/Xlib-xcb.h>
#include <xcb/composite.h>
#include <cstdio>
#include <optional>
#include <vector>

namespace xcb {

  struct ReplyDeleter {
    template <typename T>
    void operator()(T* ptr) const {
      free(const_cast<std::remove_const_t<T>*>(ptr));
    }
  };

  template <typename T>
  using Reply = std::unique_ptr<T, ReplyDeleter>;

  static std::optional<xcb_atom_t> getAtom(xcb_connection_t* connection, std::string_view name) {
    xcb_intern_atom_cookie_t cookie = xcb_intern_atom(connection, false, name.length(), name.data());
    auto reply = Reply<xcb_intern_atom_reply_t>{ xcb_intern_atom_reply(connection, cookie, nullptr) };
    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] Failed to get xcb atom.\n");
      return std::nullopt;
    }
    xcb_atom_t atom = reply->atom;
    return atom;
  }

  template <typename T>
  static std::optional<T> getPropertyValue(xcb_connection_t* connection, xcb_atom_t atom) {
    static_assert(sizeof(T) % 4 == 0);

    xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(connection)).data;

    xcb_get_property_cookie_t cookie = xcb_get_property(connection, false, screen->root, atom, XCB_ATOM_CARDINAL, 0, sizeof(T) / sizeof(uint32_t));
    auto reply = Reply<xcb_get_property_reply_t>{ xcb_get_property_reply(connection, cookie, nullptr) };
    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] Failed to read T root window property.\n");
      return std::nullopt;
    }

    if (reply->type != XCB_ATOM_CARDINAL) {
      fprintf(stderr, "[Gamescope WSI] Atom of T was wrong type. Expected XCB_ATOM_CARDINAL.\n");
      return std::nullopt;
    }

    T value = *reinterpret_cast<const T *>(xcb_get_property_value(reply.get()));
    return value;
  }

  template <typename T>
  static std::optional<T> getPropertyValue(xcb_connection_t* connection, std::string_view name) {
    std::optional<xcb_atom_t> atom = getAtom(connection, name);
    if (!atom)
      return std::nullopt;

    return getPropertyValue<T>(connection, *atom);
  }

  template <typename T>
  static std::optional<T> getPropertyValue(xcb_connection_t* connection, xcb_window_t window, std::string_view name) {
    static_assert(sizeof(T) % 4 == 0);

    std::optional<xcb_atom_t> atom = getAtom(connection, name);
    if (!atom)
      return std::nullopt;

    xcb_get_property_cookie_t cookie = xcb_get_property(connection, false, window, *atom, XCB_ATOM_CARDINAL, 0, sizeof(T) / sizeof(uint32_t));
    auto reply = Reply<xcb_get_property_reply_t>{ xcb_get_property_reply(connection, cookie, nullptr) };
    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] getPropertyValue: xcb_get_property failed for window 0x%x.\n", window);
      return std::nullopt;
    }

    // An absent property is expected, eg. on non-Wine windows.
    if (reply->type != XCB_ATOM_CARDINAL || xcb_get_property_value_length(reply.get()) < int(sizeof(T)))
      return std::nullopt;

    T value = *reinterpret_cast<const T *>(xcb_get_property_value(reply.get()));
    return value;
  }

  static std::optional<xcb_window_t> getParentWindow(xcb_connection_t* connection, xcb_window_t window) {
    xcb_query_tree_cookie_t cookie = xcb_query_tree(connection, window);
    auto reply = Reply<xcb_query_tree_reply_t>{ xcb_query_tree_reply(connection, cookie, nullptr) };
    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] getParentWindow: xcb_query_tree failed for window 0x%x.\n", window);
      return std::nullopt;
    }
    if (reply->root == window || reply->parent == reply->root)
      return std::nullopt;
    return reply->parent;
  }

  static bool isOverrideRedirect(xcb_connection_t* connection, xcb_window_t window) {
    xcb_get_window_attributes_cookie_t cookie = xcb_get_window_attributes(connection, window);
    auto reply = Reply<xcb_get_window_attributes_reply_t>{ xcb_get_window_attributes_reply(connection, cookie, nullptr) };
    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] isOverrideRedirect: xcb_get_window_attributes failed for window 0x%x.\n", window);
      return false;
    }
    return reply->override_redirect;
  }

  static bool hasProperty(xcb_connection_t* connection, xcb_window_t window, xcb_atom_t atom) {
    xcb_get_property_cookie_t cookie = xcb_get_property(connection, false, window, atom, XCB_GET_PROPERTY_TYPE_ANY, 0, 0);
    auto reply = Reply<xcb_get_property_reply_t>{ xcb_get_property_reply(connection, cookie, nullptr) };
    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] hasProperty: xcb_get_property failed for window 0x%x.\n", window);
      return false;
    }
    return reply->type != XCB_NONE;
  }

  // AGS: the managed toplevel of process [pid] that Gamescope should show: Gamescope's focused
  // window when it is ours, else our largest real (not override-redirect, not 1x1) root child,
  // viewable ones first. Wine's offscreen client windows sit under a hidden 1x1 parent instead.
  static std::optional<xcb_window_t> getOwnToplevel(xcb_connection_t* connection, uint32_t pid) {
    auto pidAtom = getAtom(connection, "_NET_WM_PID");
    if (!pidAtom)
      return std::nullopt;
    auto pidOf = [&](xcb_window_t w) -> std::optional<uint32_t> {
      auto cookie = xcb_get_property(connection, false, w, *pidAtom, XCB_ATOM_CARDINAL, 0, 1);
      auto reply = Reply<xcb_get_property_reply_t>{ xcb_get_property_reply(connection, cookie, nullptr) };
      if (!reply || reply->type != XCB_ATOM_CARDINAL || xcb_get_property_value_length(reply.get()) < 4)
        return std::nullopt;
      return *reinterpret_cast<const uint32_t *>(xcb_get_property_value(reply.get()));
    };
    xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(connection)).data;
    if (auto focusAtom = getAtom(connection, "GAMESCOPE_FOCUSED_WINDOW")) {
      auto cookie = xcb_get_property(connection, false, screen->root, *focusAtom, XCB_ATOM_CARDINAL, 0, 1);
      auto reply = Reply<xcb_get_property_reply_t>{ xcb_get_property_reply(connection, cookie, nullptr) };
      if (reply && reply->type == XCB_ATOM_CARDINAL && xcb_get_property_value_length(reply.get()) >= 4) {
        xcb_window_t focused = *reinterpret_cast<const uint32_t *>(xcb_get_property_value(reply.get()));
        if (focused && pidOf(focused) == pid)
          return focused;
      }
    }
    auto tree = Reply<xcb_query_tree_reply_t>{ xcb_query_tree_reply(connection, xcb_query_tree(connection, screen->root), nullptr) };
    if (!tree)
      return std::nullopt;
    std::optional<xcb_window_t> best;
    uint64_t bestScore = 0;
    xcb_window_t* children = xcb_query_tree_children(tree.get());
    for (int i = 0; i < xcb_query_tree_children_length(tree.get()); i++) {
      xcb_window_t w = children[i];
      auto attrs = Reply<xcb_get_window_attributes_reply_t>{ xcb_get_window_attributes_reply(connection, xcb_get_window_attributes(connection, w), nullptr) };
      auto geom = Reply<xcb_get_geometry_reply_t>{ xcb_get_geometry_reply(connection, xcb_get_geometry(connection, w), nullptr) };
      if (!attrs || !geom || attrs->override_redirect || geom->width <= 1 || geom->height <= 1 || pidOf(w) != pid)
        continue;
      uint64_t score = uint64_t(geom->width) * geom->height + (attrs->map_state == XCB_MAP_STATE_VIEWABLE ? (uint64_t(1) << 40) : 0);
      if (score > bestScore) {
        bestScore = score;
        best = w;
      }
    }
    return best;
  }

  static std::optional<xcb_window_t> getToplevelWindow(xcb_connection_t* connection, xcb_window_t window) {
    for (;;) {
      xcb_query_tree_cookie_t cookie = xcb_query_tree(connection, window);
      auto reply = Reply<xcb_query_tree_reply_t>{ xcb_query_tree_reply(connection, cookie, nullptr) };

      if (!reply) {
        fprintf(stderr, "[Gamescope WSI] getToplevelWindow: xcb_query_tree failed for window 0x%x.\n", window);
        return std::nullopt;
      }

      if (reply->root == reply->parent)
        return window;

      window = reply->parent;
    }
  }

  struct SiblingInfo {
    bool viewable;
    uint16_t width, height;
  };

  // AGS: a child may flip at its own size inside a root-sized toplevel only as a direct
  // child (its geometry is then relative to the toplevel) with no viewable sibling larger
  // than 1x1 (GDI or launcher content would vanish under the bypassed picture).
  static bool aloneInToplevel(xcb_window_t parent, xcb_window_t toplevel, const std::vector<SiblingInfo>& siblings) {
    if (parent != toplevel)
      return false;
    for (const auto& sibling : siblings) {
      if (sibling.viewable && (sibling.width > 1 || sibling.height > 1))
        return false;
    }
    return true;
  }

  // AGS: aloneInToplevel from the server, in two pipelined round trips (one with no
  // siblings). Any query failure says no.
  static bool isOnlyViewableDirectChild(xcb_connection_t* connection, xcb_window_t window, xcb_window_t toplevel) {
    auto ownCookie = xcb_query_tree(connection, window);
    auto toplevelCookie = xcb_query_tree(connection, toplevel);
    auto own = Reply<xcb_query_tree_reply_t>{ xcb_query_tree_reply(connection, ownCookie, nullptr) };
    auto tree = Reply<xcb_query_tree_reply_t>{ xcb_query_tree_reply(connection, toplevelCookie, nullptr) };
    if (!own || !tree || own->parent != toplevel)
      return false;

    std::vector<xcb_get_window_attributes_cookie_t> attrCookies;
    std::vector<xcb_get_geometry_cookie_t> geomCookies;
    xcb_window_t* children = xcb_query_tree_children(tree.get());
    for (int i = 0; i < xcb_query_tree_children_length(tree.get()); i++) {
      if (children[i] == window)
        continue;
      attrCookies.push_back(xcb_get_window_attributes(connection, children[i]));
      geomCookies.push_back(xcb_get_geometry(connection, children[i]));
    }
    // Collect every reply, even after a failure, so none is left queued.
    bool ok = true;
    std::vector<SiblingInfo> siblings;
    for (size_t i = 0; i < attrCookies.size(); i++) {
      auto attrs = Reply<xcb_get_window_attributes_reply_t>{ xcb_get_window_attributes_reply(connection, attrCookies[i], nullptr) };
      auto geom = Reply<xcb_get_geometry_reply_t>{ xcb_get_geometry_reply(connection, geomCookies[i], nullptr) };
      if (!attrs || !geom) {
        ok = false;
        continue;
      }
      siblings.push_back({ attrs->map_state == XCB_MAP_STATE_VIEWABLE, geom->width, geom->height });
    }
    return ok && aloneInToplevel(own->parent, toplevel, siblings);
  }

  static std::optional<VkRect2D> getWindowRect(xcb_connection_t* connection, xcb_window_t window) {
    xcb_get_geometry_cookie_t cookie = xcb_get_geometry(connection, window);
    auto reply = Reply<xcb_get_geometry_reply_t>{ xcb_get_geometry_reply(connection, cookie, nullptr) };
    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] getWindowRect: xcb_get_geometry failed for window 0x%x.\n", window);
      return std::nullopt;
    }

    VkRect2D rect = {
      .offset = { reply->x, reply->y },
      .extent = { reply->width, reply->height },
    };

    return rect;
  }

  static VkRect2D clip(VkRect2D parent, VkRect2D child) {
    return VkRect2D {
      .offset = child.offset,
      .extent = VkExtent2D {
        .width  = std::min<uint32_t>(child.extent.width,  std::max<int32_t>(parent.extent.width  - child.offset.x, 0)),
        .height = std::min<uint32_t>(child.extent.height, std::max<int32_t>(parent.extent.height - child.offset.y, 0)),
      },
    };
  }

  static VkExtent2D max(VkExtent2D a, VkExtent2D b) {
    return VkExtent2D {
      .width  = std::max<uint32_t>(a.width,  b.width),
      .height = std::max<uint32_t>(a.height, b.height),
    };
  }

  static std::optional<VkExtent2D> getLargestObscuringChildWindowSize(xcb_connection_t* connection, xcb_window_t window) {
    VkExtent2D largestExtent = {};

    xcb_query_tree_cookie_t cookie = xcb_query_tree(connection, window);
    auto reply = Reply<xcb_query_tree_reply_t>{ xcb_query_tree_reply(connection, cookie, nullptr) };

    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] getLargestObscuringWindowSize: xcb_query_tree failed for window 0x%x.\n", window);
      return std::nullopt;
    }

    auto ourRect = getWindowRect(connection, window);
    if (!ourRect) {
      fprintf(stderr, "[Gamescope WSI] getLargestObscuringWindowSize: getWindowRect failed for main window 0x%x.\n", window);
      return std::nullopt;
    }

    xcb_window_t* children = xcb_query_tree_children(reply.get());
    for (uint32_t i = 0; i < reply->children_len; i++) {
      xcb_window_t child = children[i];

      xcb_get_window_attributes_cookie_t attributeCookie = xcb_get_window_attributes(connection, child);
      auto attributeReply = Reply<xcb_get_window_attributes_reply_t>{ xcb_get_window_attributes_reply(connection, attributeCookie, nullptr) };

      const bool obscuring =
        attributeReply &&
        attributeReply->map_state == XCB_MAP_STATE_VIEWABLE &&
        !attributeReply->override_redirect;

      if (obscuring) {
        if (auto childRect = getWindowRect(connection, child)) {
          VkRect2D clippedRect = clip(*ourRect, *childRect);
          largestExtent = max(largestExtent, clippedRect.extent);
        }
      }
    }

    return largestExtent;
  }

}

inline int32_t iabs(int32_t a) {
  if (a < 0)
    return -a;

  return a;
}
