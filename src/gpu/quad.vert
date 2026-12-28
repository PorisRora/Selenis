// SPDX-License-Identifier: GPL-3.0-or-later
precision highp float;
attribute vec2 corner;
uniform vec4 linear;
uniform vec2 origin;
uniform vec4 uvRect;
varying highp vec2 coord;
void main(){
    gl_Position=vec4(origin+linear.xy*corner.x+linear.zw*corner.y,0.0,1.0);
    coord=uvRect.xy+corner*uvRect.zw;
}
