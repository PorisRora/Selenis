// SPDX-License-Identifier: GPL-3.0-or-later
precision highp float;
varying highp vec2 coord;
uniform sampler2D image;
uniform sampler2D maskImage;
uniform sampler2D previous;
uniform vec4 tint;
uniform float opacity;
uniform vec2 maskRange;
uniform bool masked;
uniform bool flipY;
uniform bool premultiplied;
uniform vec4 sampleLimits;
uniform bool isTextured;
uniform bool invert;
uniform bool grey;
uniform bool transition;
uniform vec3 colorKey;
uniform int blend;
float coverage(float value) {
    float width=maskRange.y;
    if(width<0.0)return value;
    if(width==0.0)return step(value,maskRange.x);
    return clamp((maskRange.x+width-value)/(2.0*width),0.0,1.0);
}
void main(){
    vec2 uv=vec2(coord.x,flipY?1.0-coord.y:coord.y);
    vec4 src=isTextured?texture2D(image,clamp(uv,sampleLimits.xy,sampleLimits.zw)):vec4(1.0);
    if(premultiplied && src.a>0.0)src.rgb/=src.a;
    if(blend==5){gl_FragColor=vec4(src.rgb,1.0);return;}
    if(blend==6){gl_FragColor=src;return;}
    if(transition){
        float p=masked?coverage(texture2D(maskImage,coord).a):opacity;
        gl_FragColor=vec4(mix(texture2D(previous,uv).rgb,src.rgb,p),1.0);
        return;
    }
    if(blend==3 && all(lessThan(abs(src.rgb-colorKey),vec3(0.5/255.0))))discard;
    float alpha=src.a*tint.a;
    if(masked)alpha*=coverage(texture2D(maskImage,coord).a);
    vec3 rgb=src.rgb;
    if(invert)rgb=1.0-rgb;
    if(grey)rgb=vec3(dot(rgb,vec3(0.298912,0.586611,0.114478)));
    rgb*=tint.rgb;
    if(blend==2)gl_FragColor=vec4(mix(vec3(1.0),rgb,alpha),alpha);
    else gl_FragColor=vec4(rgb*alpha,alpha);
}
