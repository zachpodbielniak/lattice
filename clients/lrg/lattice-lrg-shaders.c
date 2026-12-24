/* lattice-lrg-shaders.c - the backgrounds scenes name
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each is a snippet for libregnum's paint shader (docs/modules/paint in
 * libregnum, "User effects"): one function giving the colour of a pixel
 * from its place, the time and three colours.  A scene's own .glsl file
 * follows the same contract (docs/frontends/lrg/custom-scenes.org).
 *
 * color1 is the ground, color2 and color3 the light.  In a light theme the
 * ground is bright, so light is mixed in rather than added, which keeps
 * both kinds of theme looking right.
 */

#include "lattice-lrg-private.h"

#include <string.h>

/* how dark the ground is: 1 for a dark theme, 0 for a light one */
#define DARK "float dark=1.0-smoothstep(0.35,0.65,dot(fx.color1.rgb,vec3(0.3,0.6,0.1)));"

/* Nebula: two clouds of folded noise, three depths of stars. */
static const gchar nebula[] =
	"vec3 neb_light(vec3 g,vec3 c,float a,float dark){return mix(mix(g,c,clamp(a*0.55,0.0,1.0)),g+c*a,dark);}\n"
	"float neb_star(vec2 p,float s,float t){\n"
	"	vec2 g=floor(p*s);vec2 f=fract(p*s)-0.5;float h=lrg_hash(g);\n"
	"	if(h<0.90)return 0.0;\n"
	"	vec2 o=vec2(lrg_hash(g+7.1),lrg_hash(g+3.7))-0.5;\n"
	"	float d=length(f-o*0.7);float tw=0.65+0.35*sin(t*(0.6+h*2.0)+h*40.0);\n"
	"	return smoothstep(0.10*(h-0.86)*8.0,0.0,d)*tw;\n"
	"}\n"
	"vec4 lrg_effect(LrgEffect fx){\n"
	"	vec2 p=(fx.pixel-0.5*fx.size)/fx.size.y*fx.scale;float t=fx.time;\n"
	"	" DARK "\n"
	"	vec2 q=vec2(lrg_fbm(p*1.6+vec2(t*0.012,0.0)),lrg_fbm(p*1.6+vec2(5.2,1.3-t*0.010)));\n"
	"	float n=lrg_fbm(p*2.1+2.4*q+vec2(1.7,9.2));\n"
	"	float m=lrg_fbm(p*3.3-1.8*q+vec2(8.3,2.8));\n"
	"	float a=smoothstep(0.38,0.85,n)*fx.intensity;\n"
	"	float b=smoothstep(0.42,0.90,m*0.6+q.y*0.5)*fx.intensity;\n"
	"	vec3 c=fx.color1.rgb*mix(1.0,0.55,dark);\n"
	"	c=neb_light(c,fx.color2.rgb,a*0.55,dark);\n"
	"	c=neb_light(c,fx.color3.rgb,b*0.42,dark);\n"
	"	c=neb_light(c,fx.color2.rgb,pow(a*b,2.0)*0.6,dark);\n"
	"	float s=neb_star(p+vec2(t*0.0015,0.0),26.0,t)*0.55+neb_star(p+vec2(t*0.003,0.0)+3.1,14.0,t)*0.9\n"
	"		+neb_star(p+vec2(t*0.006,0.0)+7.7,7.0,t)*1.2;\n"
	"	c=mix(mix(c,fx.color2.rgb,clamp(s*0.5,0.0,1.0)),c+mix(vec3(1.0),fx.color3.rgb,0.25)*s,dark);\n"
	"	c*=1.0-0.35*dark*dot(p*0.7,p*0.7);\n"
	"	return vec4(clamp(c,0.0,1.0),1.0);\n"
	"}\n";

/* Hologrid: a floor running to the horizon, a scan, a slow dial. */
static const gchar hologrid[] =
	"vec3 hol_light(vec3 g,vec3 c,float a,float dark){return mix(mix(g,c,clamp(a*0.7,0.0,1.0)),g+c*a,dark);}\n"
	"float hol_line(float v,float w){float d=abs(fract(v-0.5)-0.5);return smoothstep(w,0.0,d);}\n"
	"vec4 lrg_effect(LrgEffect fx){\n"
	"	vec2 p=(fx.pixel-0.5*fx.size)/fx.size.y*fx.scale;float t=fx.time;\n"
	"	" DARK "\n"
	"	vec3 c=fx.color1.rgb*mix(1.0,0.55-0.2*length(p),dark);\n"
	"	float horizon=0.02;float g=0.0;\n"
	"	if(p.y>horizon){\n"
	"		float z=0.20/(p.y-horizon+0.02);vec2 w=vec2(p.x*z*4.0,z*3.0+t*0.25);\n"
	"		g=(hol_line(w.x,0.03+0.012*z)+hol_line(w.y,0.03+0.012*z))*exp(-z*0.20);\n"
	"	}else{\n"
	"		vec2 k=abs(fract(p*18.0)-0.5);\n"
	"		g=smoothstep(0.07,0.0,length(k-0.5))*0.45+(hol_line(p.x*4.5,0.012)+hol_line(p.y*4.5,0.012))*0.12;\n"
	"	}\n"
	"	c=hol_light(c,fx.color2.rgb,g*0.42*fx.intensity,dark);\n"
	"	c=hol_light(c,fx.color2.rgb,exp(-abs(p.y-horizon)*26.0)*0.22*fx.intensity,dark);\n"
	"	float d=fx.uv.y-fract(t*0.07);\n"
	"	c=hol_light(c,fx.color3.rgb,(exp(-abs(d)*240.0)*0.5+(d<0.0?exp(d*11.0)*0.10:0.0))*fx.intensity,dark);\n"
	"	vec2 r=p-vec2(0.42,-0.14);float l=length(r);float an=atan(r.y,r.x);\n"
	"	float ring=smoothstep(0.003,0.0,abs(l-0.32))+smoothstep(0.004,0.0,abs(l-0.25))*step(0.0,sin(an*3.0+t*0.4))\n"
	"		+smoothstep(0.012,0.0,abs(l-0.285))*step(0.75,sin(an*48.0-t*0.2));\n"
	"	c=hol_light(c,fx.color2.rgb,ring*0.40*fx.intensity,dark);\n"
	"	return vec4(clamp(c,0.0,1.0),1.0);\n"
	"}\n";

/* Flow: colour folded into itself, like oil on water. */
static const gchar flow[] =
	"vec4 lrg_effect(LrgEffect fx){\n"
	"	vec2 p=(fx.pixel-0.5*fx.size)/fx.size.y*fx.scale;float t=fx.time*0.06;vec2 w=p;\n"
	"	" DARK "\n"
	"	for(int i=0;i<4;i++){float k=float(i)+1.0;\n"
	"		w.x+=0.42/k*sin(k*1.7*w.y+t*(1.0+0.3*k)+k*1.3);\n"
	"		w.y+=0.36/k*cos(k*1.5*w.x-t*(1.1+0.2*k)+k*2.1);}\n"
	"	float a=0.5+0.5*sin(w.x*2.1+t);float b=0.5+0.5*sin(w.y*2.4-t*1.3+1.0);\n"
	"	float r=0.5+0.5*sin((w.x+w.y)*2.6+t*0.7);\n"
	"	float i=fx.intensity*mix(0.55,1.0,dark);\n"
	"	vec3 c=mix(fx.color1.rgb*mix(1.0,0.6,dark),fx.color2.rgb,smoothstep(0.35,1.0,a)*0.60*i);\n"
	"	c=mix(c,fx.color3.rgb,smoothstep(0.45,1.0,b)*0.50*i);\n"
	"	c+=mix(fx.color2.rgb,fx.color3.rgb,a)*pow(r,9.0)*0.22*i*dark;\n"
	"	return vec4(clamp(c,0.0,1.0),1.0);\n"
	"}\n";

/* Caustics: light through moving water, brightest near the surface. */
static const gchar caustics[] =
	"vec3 cau_light(vec3 g,vec3 c,float a,float dark){return mix(mix(g,c,clamp(a*0.8,0.0,1.0)),g+c*a,dark);}\n"
	"float cau_net(vec2 p,float t){\n"
	"	vec2 i=p;float c=1.0;\n"
	"	for(int n=0;n<4;n++){float k=t*(1.0-3.5/float(n+1));\n"
	"		i=p+vec2(cos(k-i.x)+sin(k+i.y),sin(k-i.y)+cos(k+i.x));\n"
	"		c+=1.0/length(vec2(p.x/(sin(i.x+k)/0.005),p.y/(cos(i.y+k)/0.005)));}\n"
	"	c/=4.0;c=1.17-pow(c,1.4);return clamp(pow(abs(c),8.0),0.0,1.0);\n"
	"}\n"
	"vec4 lrg_effect(LrgEffect fx){\n"
	"	vec2 p=fx.pixel/fx.size.y*fx.scale;float t=fx.time;float depth=fx.uv.y;\n"
	"	" DARK "\n"
	"	vec3 top=mix(fx.color1.rgb,fx.color2.rgb,mix(0.30,0.40,dark));\n"
	"	vec3 c=mix(top,fx.color1.rgb*mix(0.96,0.45,dark),smoothstep(0.0,1.0,depth));\n"
	"	float net=cau_net(mod(p*5.5,6.28318)-250.0,t*0.45);\n"
	"	c=cau_light(c,mix(fx.color2.rgb,vec3(1.0),0.35),net*(1.0-depth*0.8)*0.34*fx.intensity,dark);\n"
	"	float x=p.x+p.y*0.45;\n"
	"	float ray=lrg_noise(vec2(x*5.0+t*0.05,t*0.07))*lrg_noise(vec2(x*11.0-t*0.04,3.0));\n"
	"	c=cau_light(c,fx.color3.rgb,pow(ray,1.4)*(1.0-smoothstep(0.0,0.95,depth))*0.80*fx.intensity,dark);\n"
	"	return vec4(clamp(c,0.0,1.0),1.0);\n"
	"}\n";

/* The source of one of lattice's own effects; NULL for libregnum's. */
const gchar *
lattice_lrg_shader(
	const gchar *effect
){
	static const struct { const gchar *name; const gchar *source; } all[] = {
		{ "nebula", nebula }, { "hologrid", hologrid }, { "flow", flow }, { "caustics", caustics }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(all); i++)
		if (g_strcmp0(all[i].name, effect) == 0)
			return all[i].source;
	return NULL;
}
