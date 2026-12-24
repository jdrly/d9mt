#pragma once

namespace dxvk::backend {

  /**
   * \brief Whether a dynamic-state flush sends the triangle fill mode (D3DRS_FILLMODE, #161)
   *
   * A new render encoder starts in Fill, so on its first flush ('first': m_dynValid was reset
   * when materializePass started the encoder) only Lines needs a command. After that, only a
   * change needs a command.
   *
   * \param [in] first The encoder's first dynamic-state flush
   * \param [in] lines The draw wants MTLTriangleFillModeLines
   * \param [in] lastLines What the encoder was last told (ignored when \p first)
   */
  inline bool fillModeNeedsCommand(bool first, bool lines, bool lastLines) {
    return first ? lines : lines != lastLines;
  }

}
