#pragma once

#include <algorithm>
#include <cstdint>

namespace dxvk {

  enum class D3D9CmdType : uint32_t {
    None,
    Draw,
    DrawIndexed,
    PendingRange,
  };

  struct D3D9VertexRange {
    uint32_t offset;
    uint32_t length;

    D3D9VertexRange(uint32_t start, uint32_t size)
    : offset(std::min(start, size)), length(size - offset) { }

    template<typename Context>
    void bind(Context* ctx, uint32_t slot, uint32_t stride) const {
      ctx->bindVertexBufferRange(slot, offset, length, stride);
    }
  };

  struct D3D9DrawBatch {
    D3D9CmdType type = D3D9CmdType::None;
    D3D9VertexRange range = { 0, 0 };

    bool pending() const {
      return type == D3D9CmdType::PendingRange;
    }

    template<typename Stream, typename Buffer>
    bool deferOffset(Stream& stream, uint32_t slot, Buffer* buffer, uint32_t offset, uint32_t stride) {
      if (slot || !buffer || stream.vertexBuffer != buffer || stream.offset == offset
       || !stride || stream.stride != stride)
        return false;

      stream.offset = offset;
      range = { offset, stream.length };
      type = D3D9CmdType::PendingRange;
      return true;
    }

    D3D9VertexRange take() {
      type = D3D9CmdType::None;
      return range;
    }

    template<typename Cmd>
    auto fuse(uint32_t stride, Cmd draw) {
      return [binding = take(), stride, draw] (auto* ctx, auto* args, uint32_t count) {
        binding.bind(ctx, 0, stride);
        draw(ctx, args, count);
      };
    }
  };

}
