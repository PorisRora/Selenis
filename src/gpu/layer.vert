// SPDX-License-Identifier: GPL-3.0-or-later
precision highp float;
attribute vec2 corner;
uniform vec4 selenisQuad;
uniform vec2 selenisOrigin;
uniform vec4 selenisRect;
uniform bool selenisFlip;
varying highp vec2 resultCoord0;
varying highp vec2 resultCoord1;
void main(){
    vec2 pos=selenisOrigin+selenisQuad.xy*corner.x+selenisQuad.zw*corner.y;
    gl_Position=vec4(pos,0.0,1.0);
    resultCoord0=(pos+1.0)*0.5;
    resultCoord1=selenisRect.xy+corner*selenisRect.zw;
    if(selenisFlip)resultCoord1.y=1.0-resultCoord1.y;
}
