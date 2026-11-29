#pragma once
#include <cstdint>
#ifdef __SWITCH__
#include <switch.h>
namespace whj2 {
struct JoyConInput {float viewAxis=0,viewAxisY=0;int direction=0,horizontal=0;bool confirm=false,back=false,save=false,load=false,menu=false,history=false,autoToggle=false,skipToggle=false,upperMenu=false,fps=false,resetView=false;};
class JoyCon {
 PadState pad{};int heldDirection=0;uint64_t repeatAt=0;
public:
 JoyCon();JoyConInput poll(uint64_t milliseconds);
};
}
#endif
