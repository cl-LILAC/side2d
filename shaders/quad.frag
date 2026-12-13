#version 450
layout(binding=0) uniform sampler2D atlas;
layout(location=0) in vec2 uv;
layout(location=1) in vec2 pos;
layout(location=2) flat in vec2 size;
layout(location=3) flat in vec4 color;
layout(location=4) flat in float radius;
layout(location=5) flat in vec4 secondary;
layout(location=6) flat in uint kind;
layout(location=7) flat in float stroke;
layout(location=8) flat in vec4 endpoints;
layout(location=0) out vec4 outColor;
void main() {
    vec4 tint=color;
    float r=clamp(radius,0.0,min(size.x,size.y)*0.5);
    vec2 d=abs(pos-size*0.5)-size*0.5+r;
    float dist=length(max(d,0))+min(max(d.x,d.y),0)-r;
    float alpha=radius<0 ? texture(atlas,uv).r
              : (radius==0.0 && kind==0u) ? 1.0
              : clamp(0.5-dist,0,1);
    if(kind==1) tint=mix(secondary,color,clamp(-dist-stroke+0.5,0,1));
    if(kind==2 || kind==3) tint=mix(color,secondary,kind==2 ? pos.y/size.y : pos.x/size.x);
    if(kind==4) alpha=1.0-smoothstep(-2*stroke,0,dist);
    if(kind==5){
        vec2 a=endpoints.xy, ab=endpoints.zw-a;
        vec2 nearest=a+ab*clamp(dot(pos-a,ab)/max(dot(ab,ab),0.0001),0,1);
        alpha=clamp(stroke*0.5+0.5-distance(pos,nearest),0,1);
    }
    if(kind==6u){
        vec4 texel=texture(atlas,uv);
        outColor=vec4(texel.rgb*tint.rgb,texel.a*tint.a*alpha);
        return;
    }
    outColor=vec4(tint.rgb,tint.a*alpha);
}
