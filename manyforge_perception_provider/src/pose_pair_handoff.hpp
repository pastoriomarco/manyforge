#pragma once

#include <optional>
#include <utility>

#include "manyforge_perception_provider/provider_model.hpp"

namespace manyforge::perception
{

// The sequencer's executor owns these slots. The worker only owns the
// checked pair's derived input and may outlive that pair's action goal.
template<typename PoseMessage, typename MatrixMessage>
class PosePairHandoff
{
public:
  bool has_pose() const {return static_cast<bool>(pose_);}
  bool has_matrix() const {return static_cast<bool>(matrix_);}

  void SetPose(PoseMessage pose) {pose_ = std::move(pose);}
  void SetMatrix(MatrixMessage matrix) {matrix_ = std::move(matrix);}

  void ClearPair()
  {
    pose_ = {};
    matrix_ = {};
  }

  std::optional<std::pair<PoseMessage, MatrixMessage>> TakePair()
  {
    if (!pose_ || !matrix_ || checking_) {return std::nullopt;}
    return std::pair{std::exchange(pose_, {}), std::exchange(matrix_, {})};
  }

  void BeginCheck(
    std::vector<std::uint8_t> & painted_mask, std::vector<std::uint8_t> & worker_mask,
    Box & painted_box, Box & worker_box)
  {
    checking_ = true;
    std::swap(painted_mask, worker_mask);
    std::swap(painted_box, worker_box);
  }

  bool FinishCheck(Nanoseconds stamp, std::optional<Nanoseconds> awaited_stamp)
  {
    checking_ = false;
    return awaited_stamp == stamp;
  }

private:
  PoseMessage pose_;
  MatrixMessage matrix_;
  bool checking_{};
};

}  // namespace manyforge::perception
