# PC 图层 HLSL 子集

`src/gpu/hlsl.rs` 的 `translate` 在内存中生成 GLSL ES 1.00 片元源码，以及本次绘制的采样和混合状态。模块只用 Rust 标准库，不读取其他文件。GPU 宿主负责实际编译、链接、反射和绑定。转换成功只说明源码属于可翻译范围，不代表目标驱动已通过。

## 接口

- 无 FX 指定时先选 `ps`，只有缺少该函数才选 `main`。已定义的 `ps` 出错直接拒绝。单个 `technique` 内只允许一个 `pass`，显式入口支持 `vs_2_0`、`vs_3_0`、`ps_2_0`、`ps_3_0`。顶点函数必须直接按同一语义透传位置和纹理坐标。改变几何或 UV 时需要独立顶点阶段，当前接口返回错误。
- `TEXCOORD` 和 `TEXCOORD0` 映射到背景 `resultCoord0`，`TEXCOORD1` 映射到前景 `resultCoord1`，均为 highp vec2。支持独立参数和输入结构体。未使用的额外语义可保留，读取未提供的系统输入则拒绝。
- 片元输出为单个 float4，语义限 `COLOR`、`COLOR0`、`SV_Target` 或 `SV_Target0`。可直接返回、写入 out 参数或返回单字段结构体。输出使用 `gl_FragColor`，保持原片元颜色和透明度。
- 纹理使用逻辑名 `textureBack`、`textureFore`、`textureMask` 和用户绑定名。接受 `sampler2D` 配合 `tex2D`、`Texture2D` 配合 `SamplerState` 的 `.Sample`，以及 FX 的 `texture` 和显式 `sampler_state`。支持带下标的覆盖状态，槽号为 0–31，必须明确关联已声明的纹理。
- 允许 `Texture2D : register(tN)`、`SamplerState` 和 `sampler2D` 的 `register(sN)`、`cbuffer : register(bN)`。这里的 N 是 0–31 的十进制编号，每类独立检查。拒绝同类显式声明重叠、类型错误、越界和多空间声明。实际绑定按逻辑名称进行，前景和辅助纹理即使共享同一采样器也分别取图，源寄存器号不直接用作 GLES 纹理单元。
- 过滤仅接受配对且相同的 POINT 或 LINEAR，寻址仅接受 CLAMP。采样状态和混合方式通过 Rust 类型交给 GLES，不从源码注释推断。允许 CullMode NONE 和 ZEnable false。省略 `AlphaBlendEnable` 或设为 true 时沿用图层混合。设为 false 时只在当前四边形的裁剪范围内写入片元输出的完整 RGBA，绘制后恢复混合。拒绝多 pass、重复或冲突的状态。
- 活动常量支持标量 float、标量数组、float4 一维数组和内置 float3 `colorMultiply`。内置 `alpha`、`maskTransitionVague` 和 `maskTransitionStep` 为标量。全局声明或 cbuffer 字段按逻辑名平铺，只为被入口使用的绑定生成 uniform。

## 运算与限制

支持标量和向量构造、分量重排与赋值、标量广播、条件分支、三元表达式、固定上限的整数 for 循环、数值对象宏、无递归数值辅助函数，以及点积、插值、饱和、三角与常用数学函数。循环展开后访问数组，索引必须可在转换期确定。读取 `float4 weights[2]` 这样的打包数组时，`weights[row][lane]` 的行号与分量分别检查范围，分量转为静态选择。拒绝外部 include、函数宏、任意动态循环、矩阵、动态索引、未初始化分量读取和未知操作。

源文件上限 256 KiB，展开文本和输出各 512 KiB，最多 65536 个词元和 65536 个求值步骤。词法、表达式、语句嵌套上限分别为 64、32、24。单循环最多 64 次，累计展开最多 512 次，展开调用链后最多 256 次纹理读取。最多 128 个活动绑定和 4096 个标量分量。宿主仍按设备纹理单元及单个常量容量施加更严格的上限。

同文件合成测试覆盖寄存器冲突、权重索引、双向模糊采样、透明度遮罩、输入输出结构、常量与辅助函数、入口选择、越界和拒绝路径。Linux 下可在支持离屏 EGL 的环境运行 `cargo test --features gles --test presentation hlsl_slots -- --ignored --test-threads=1`，读回像素核对取样、局部覆盖与下一层的混合。未附带游戏源码、二进制着色器或 SDK。
