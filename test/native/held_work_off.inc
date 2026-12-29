    // deferRectClears and skipUnreadCopy switched off, for the fake contexts whose test isn't about them
    // (pass_replay_test.cpp is): nothing is ever held, so none of the calls does anything.
    struct NoImage {
      const void* ptr() const { return nullptr; }
      bool operator!=(std::nullptr_t) const { return false; }
      template<typename T> friend bool operator==(const NoImage&, const T&) { return false; }
      template<typename T> friend bool operator==(const T&, const NoImage&) { return false; }
    };
    struct ColorCopy { NoImage dst; };
    struct NoView { NoImage image; };
    ColorCopy m_heldCopy;
    NoView*   m_heldView = nullptr;
    struct { bool waiting = false, bound = false; ColorCopy copy; } m_unread;
    bool m_heldBound = false, m_deferRectClears = false, m_skipUnreadCopy = false;
    template<typename... T> static bool wholeCopy(const T&...) { return false; }
    template<typename... T> bool holdCopy(const T&...) { return false; }
    template<typename... T> bool drawReads(const T&...) { return false; }
    template<typename... T> bool canHoldRectClears(const T&...) { return true; }
    template<typename... T> bool rectClearPso(const T&...) { return true; }
    template<typename... T> void holdRectClears(const T&...) { }
    template<typename... T> void dropRectClears(const T&...) { }
    template<typename... T> void noteCopyOverwritten(const T&...) { }
    void flushHeldCopy() { }
    void settleHeldCopy() { }
    void readUnreadCopy() { }
    void waitForShaders() { }
    void takeHeldClears() { }
    void flushHeldClears() { }
    void dropHeldClears() { }
    void splitRectClears() { }
    void drawPendingRectClears() { }
