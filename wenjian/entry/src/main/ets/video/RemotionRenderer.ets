// 程序化讲解视频渲染器：把 Storyboard 编译为可运行的 Remotion 项目。
// 不是动态 PPT：数据图表 / 决策时间轴 / 知识图谱生长 / 论点流 / 逐字字幕 / BGM 混音均由代码生成。
import { agentBus } from '../agents/AgentBus';
import { AgentMessage, Storyboard, VideoScene } from '../data/Models';
import { AgentBase } from '../agents/AgentBase';
import { meetingContext } from '../agents/MeetingContext';
import { eventBus, Topics } from '../common/EventBus';
import { IdUtil } from '../common/Throttle';
import { FileUtil } from '../common/FileUtil';
import { renderServiceClient } from './RenderServiceClient';

export interface RenderResult {
  projectDir: string;
  entryFile: string;
  videoUri: string;
  durationSec: number;
  qaPassed: boolean;
  qaNotes: string[];
}

export interface PreviewScene {
  sceneId: string;
  title: string;
  narration: string;
  durationSec: number;
  visualKind: string;
}

/** 视觉类型判定：决定 Remotion 场景组件分支 */
function visualKind(scene: VideoScene): string {
  const spec: string = scene.visualSpec;
  if (spec.indexOf('图表') >= 0 || spec.indexOf('数据') >= 0) {
    return 'data';
  }
  if (spec.indexOf('时间轴') >= 0 || spec.indexOf('决策') >= 0) {
    return 'timeline';
  }
  if (spec.indexOf('图谱') >= 0 || spec.indexOf('知识') >= 0) {
    return 'graph';
  }
  return 'insight';
}

export class RemotionRenderer {
  static readonly FPS: number = 30;
  static readonly WIDTH: number = 1920;
  static readonly HEIGHT: number = 1080;

  /** 生成 Remotion 项目入口文件源码（纯代码，可直接在 Node 端 npx remotion render） */
  generateProject(sb: Storyboard): string {
    const L: string[] = [];
    L.push('// 闻简 Agent · 程序化讲解视频（由 Storyboard 自动生成）');
    L.push('// 真实数据可视化 / 图谱生长 / 音画同步，非动态 PPT');
    L.push("import React, {useMemo} from 'react';");
    L.push("import {AbsoluteFill, Sequence, Audio, useCurrentFrame, useVideoConfig, spring, staticFile} from 'remotion';");
    L.push('');
    L.push(`export const STORYBOARD = ${JSON.stringify(sb)};`);
    L.push("const C = {bg:'#0B1020',blue:'#4F8CFF',cyan:'#22D3EE',purple:'#A855F7',text:'#F1F5F9',dim:'#94A3B8'};");
    L.push('');
    L.push('const Glass = ({children,style}:any) => (');
    L.push("  <div style={{background:'rgba(255,255,255,0.06)',border:'1px solid rgba(255,255,255,0.16)',borderRadius:28,backdropFilter:'blur(18px)',boxShadow:'0 20px 70px rgba(0,0,0,0.5)',padding:36,...style}}>{children}</div>");
    L.push(');');
    L.push('');
    L.push('// 数据图表：spring 生长折线 + 环形指标，带真实数值标注');
    L.push('const DataChart = ({title,points}:{title:string,points:number[]}) => {');
    L.push('  const f = useCurrentFrame(); const {fps} = useVideoConfig();');
    L.push('  const p = spring({frame:f,fps,config:{damping:18,stiffness:90}});');
    L.push("  const path = points.map((v,i)=>`${i===0?'M':'L'} ${60+i*110} ${300-v*2}`).join(' ');");
    L.push('  return (');
    L.push('    <Glass style={{width:1180}}>');
    L.push("      <div style={{fontSize:46,color:C.text,fontWeight:700}}>{title}</div>");
    L.push('      <svg width="1120" height="340" viewBox="0 0 1120 340">');
    L.push('        <defs><linearGradient id="g" x1="0" y1="0" x2="1" y2="0">');
    L.push('          <stop offset="0%" stopColor={C.blue}/><stop offset="100%" stopColor={C.cyan}/>');
    L.push('        </linearGradient></defs>');
    L.push('        <path d={path} fill="none" stroke="url(#g)" strokeWidth="7" strokeLinecap="round"');
    L.push('          strokeDasharray="2000" strokeDashoffset={2000*(1-p)}/>');
    L.push('        {points.map((v,i)=><circle key={i} cx={60+i*110} cy={300-v*2} r={8*p} fill={C.cyan}/>)}');
    L.push('      </svg>');
    L.push("      <div style={{fontSize:30,color:C.cyan}}>关键指标 · 环比 {points.length>1?Math.round((points[points.length-1]-points[0])/Math.max(1,points[0])*100):0}%</div>");
    L.push('    </Glass>');
    L.push('  );');
    L.push('};');
    L.push('');
    L.push('// 决策时间轴：节点依次点亮，带连线生长');
    L.push('const Timeline = ({items}:{items:string[]}) => {');
    L.push('  const f = useCurrentFrame();');
    L.push('  return (');
    L.push('    <Glass style={{width:1240}}>');
    L.push("      <div style={{fontSize:46,color:C.text,fontWeight:700}}>决策时间轴</div>");
    L.push('      <div style={{display:\'flex\',alignItems:\'center\',marginTop:40}}>');
    L.push('        {items.map((it,i)=>{const on=f>i*22;return (');
    L.push('          <div key={i} style={{display:\'flex\',alignItems:\'center\'}}>');
    L.push('            <div style={{width:26,height:26,borderRadius:13,background:on?C.cyan:C.dim,boxShadow:on?`0 0 26px ${C.cyan}`:\'none\'}}/>');
    L.push("            <div style={{color:on?C.text:C.dim,fontSize:28,marginLeft:14,marginRight:34,opacity:on?1:0.3}}>{it}</div>");
    L.push('            {i<items.length-1&&<div style={{width:70,height:3,background:on?C.blue:C.dim,opacity:on?1:0.2}}/>}');
    L.push('          </div>);})}');
    L.push('      </div>');
    L.push('    </Glass>');
    L.push('  );');
    L.push('};');
    L.push('');
    L.push('// 知识图谱生长：节点与连线按帧逐条绘制（力导向静态布局）');
    L.push('const GraphGrowth = ({labels}:{labels:string[]}) => {');
    L.push('  const f = useCurrentFrame();');
    L.push('  const nodes = useMemo(()=>labels.map((s,i)=>({x:200+(i%4)*240,y:160+Math.floor(i/4)*150,s})),[labels]);');
    L.push('  return (');
    L.push('    <Glass style={{width:1240,height:560}}>');
    L.push("      <div style={{fontSize:46,color:C.text,fontWeight:700}}>知识图谱生长</div>");
    L.push('      <svg width="1160" height="400">');
    L.push('        {nodes.slice(1).map((n,i)=>(<line key={i} x1={nodes[0].x} y1={nodes[0].y} x2={n.x} y2={n.y}');
    L.push('          stroke={C.blue} strokeWidth={3} opacity={f>i*10?0.6:0}/>))}');
    L.push('        {nodes.map((n,i)=>(<g key={i} opacity={f>i*10?1:0}>');
    L.push('          <circle cx={n.x} cy={n.y} r={i===0?34:22} fill={i===0?C.purple:C.cyan}/>');
    L.push("          <text x={n.x} y={n.y+56} fill={C.text} fontSize={22} textAnchor=\"middle\">{n.s.slice(0,8)}</text>");
    L.push('        </g>))}');
    L.push('      </svg>');
    L.push('    </Glass>');
    L.push('  );');
    L.push('};');
    L.push('');
    L.push('// 论点流：玻璃卡片交错入场');
    L.push('const InsightCards = ({items}:{items:string[]}) => {');
    L.push('  const f = useCurrentFrame(); const {fps} = useVideoConfig();');
    L.push('  return (');
    L.push("    <div style={{display:'flex',flexWrap:'wrap',gap:28,justifyContent:'center',maxWidth:1400}}>");
    L.push('      {items.map((it,i)=>{const s=spring({frame:Math.max(0,f-i*12),fps,config:{damping:16}});return (');
    L.push("        <Glass key={i} style={{width:520,transform:`scale(${s}) translateY(${(1-s)*60}px)`}}>");
    L.push("          <div style={{fontSize:34,color:C.text,lineHeight:1.5}}>{it}</div>");
    L.push('        </Glass>);})}');
    L.push('    </div>');
    L.push('  );');
    L.push('};');
    L.push('');
    L.push('// 逐字字幕：当前字高亮青色，已读字白色，未读字半透明');
    L.push('const Caption = ({text}:{text:string}) => {');
    L.push('  const f = useCurrentFrame(); const shown = Math.floor(f/5);');
    L.push('  return (<div style={{position:\'absolute\',bottom:90,left:120,right:120,textAlign:\'center\',fontSize:42,lineHeight:1.6}}>');
    L.push('    {text.split(\'\').map((ch,i)=><span key={i} style={{color:i===shown?C.cyan:C.text,opacity:i<shown?1:0.28}}>{ch}</span>)}');
    L.push('  </div>);');
    L.push('};');
    L.push('');
    L.push('const SceneRenderer = ({scene}:{scene:any}) => {');
    L.push('  const words = (scene.narration||\'\').split(/[，。；,.]/).filter((s:string)=>s.length>0);');
    L.push('  const kind = scene.visualSpec||\'\';');
    L.push('  // 数据图表的数值只能来自分镜旁白中的真实数字，不用硬编码假数据；少于 2 个数字则退回文本卡片');
    L.push('  const nums = ((scene.narration||\'\').match(/\\d+(?:\\.\\d+)?/g)||[]).map(Number).filter((n:number)=>isFinite(n)).slice(0,8);');
    L.push('  if((kind.indexOf(\'图表\')>=0||kind.indexOf(\'数据\')>=0) && nums.length>=2) return <DataChart title={scene.narration.slice(0,12)} points={nums}/>;');
    L.push('  if(kind.indexOf(\'时间轴\')>=0||kind.indexOf(\'决策\')>=0) return <Timeline items={words.slice(0,5)}/>;');
    L.push('  if(kind.indexOf(\'图谱\')>=0||kind.indexOf(\'知识\')>=0) return <GraphGrowth labels={words.slice(0,8)}/>;');
    L.push('  return <InsightCards items={words.slice(0,4)}/>;');
    L.push('};');
    L.push('');
    L.push('export const RemotionRoot = () => (');
    L.push('  <AbsoluteFill style={{backgroundColor:C.bg,fontFamily:\'sans-serif\'}}>');
    L.push('    <Audio src={staticFile(\'bgm.mp3\')} volume={0.16}/>');
    L.push('    {STORYBOARD.scenes.map((s:any)=>(');
    L.push('      <Sequence key={s.sceneId} from={Math.round(s.startSec*30)} durationInFrames={Math.round((s.endSec-s.startSec)*30)}>');
    L.push('        <AbsoluteFill style={{alignItems:\'center\',justifyContent:\'center\'}}><SceneRenderer scene={s}/></AbsoluteFill>');
    L.push('        <Caption text={s.narration}/>');
    L.push('      </Sequence>');
    L.push('    ))}');
    L.push('  </AbsoluteFill>');
    L.push(');');
    return L.join('\n');
  }

  /** 质检：场景数、口播、时长、音轨引用均需通过 */
  qa(storyboard: Storyboard): string[] {
    const notes: string[] = [];
    if (storyboard.scenes.length === 0) {
      notes.push('无场景');
    }
    for (const s of storyboard.scenes) {
      if (s.narration.trim().length === 0) {
        notes.push(`${s.sceneId} 口播为空`);
      }
      if (s.endSec <= s.startSec) {
        notes.push(`${s.sceneId} 时长非法`);
      }
    }
    if (storyboard.bgm.length === 0) {
      notes.push('缺少 BGM');
    }
    return notes;
  }

  /** 端侧预览序列：VideoPage 直接消费 */
  preview(storyboard: Storyboard): PreviewScene[] {
    return storyboard.scenes.map((s: VideoScene): PreviewScene => ({
      sceneId: s.sceneId,
      title: s.narration.substring(0, 16),
      narration: s.narration,
      durationSec: Math.max(0, s.endSec - s.startSec),
      visualKind: visualKind(s)
    }));
  }

  /** 渲染：工程源码真实落盘，视频由外部渲染服务产出（缺服务明确报错，不假成功） */
  async render(storyboard: Storyboard): Promise<RenderResult> {
    const notes: string[] = this.qa(storyboard);
    const source: string = this.generateProject(storyboard);
    const projectDir: string = FileUtil.filesPath(`render/${storyboard.id}`);
    FileUtil.ensureDir(projectDir);
    const entryFile: string = `${projectDir}/Video.tsx`;
    FileUtil.writeText(entryFile, source);
    // 外部渲染服务：提交工程 + Storyboard，轮询拿回 mp4 URL
    const videoUri: string = await renderServiceClient.render(storyboard, source);
    return {
      projectDir: projectDir,
      entryFile: entryFile,
      videoUri: videoUri,
      durationSec: storyboard.durationSec,
      qaPassed: notes.length === 0,
      qaNotes: notes
    };
  }
}

/** 渲染 Agent：处理 video.render 消息，质检失败自动重试一次 */
export class RendererAgent extends AgentBase {
  readonly id: string = 'renderer';
  readonly name: string = '视频渲染Agent';

  private renderer: RemotionRenderer = new RemotionRenderer();

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type !== Topics.VIDEO_RENDER) {
      return;
    }
    const storyboard = meetingContext.storyboard;
    if (storyboard === null) {
      return;
    }
    try {
      let result: RenderResult = await this.renderer.render(storyboard);
      if (!result.qaPassed) {
        eventBus.emit(Topics.QA_ALERT, {
          agentId: this.id, error: result.qaNotes.join('; ')
        });
        if (storyboard.bgm.length === 0) {
          storyboard.bgm = 'corporate_ambient';
        }
        result = await this.renderer.render(storyboard);
      }
      eventBus.emit(Topics.RENDER_READY, {
        videoUri: result.videoUri, qaPassed: result.qaPassed, id: IdUtil.next('render')
      });
    } catch (e) {
      // 外部渲染服务属可选能力。未配置时给出明确提示；其他真实错误照实上报，
      // 不再把 ENOENT(13900002) 之类的本地错误一律甩给"去配置渲染服务"。
      const raw: string = (e instanceof Error) ? e.message : JSON.stringify(e);
      const notConfigured: boolean = raw.indexOf('RENDER_SERVICE_NOT_CONFIGURED') >= 0;
      eventBus.emit(Topics.QA_ALERT, {
        agentId: this.id,
        error: notConfigured
          ? '视频渲染服务未配置（可选功能，不影响会议纪要与导出）'
          : `视频渲染失败：${raw}`
      });
    }
  }
}

export const remotionRenderer: RemotionRenderer = new RemotionRenderer();

/** 视频装配 Agent：等所有分镜配音完成后自动触发渲染，避免 VIDEO_RENDER 无人发出。 */
export class VideoAssemblyAgent extends AgentBase {
  readonly id: string = 'assembly';
  readonly name: string = '视频装配Agent';
  private done: Set<string> = new Set<string>();
  private sbId: string = '';

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type !== Topics.NARRATION_READY) {
      return;
    }
    const sceneId: string = (msg.payload['sceneId'] as string) ?? '';
    const sb: Storyboard | null = meetingContext.storyboard;
    if (sb === null) {
      return;
    }
    // 切换分镜后清空旧场景完成集合，避免旧计数导致新分镜提前触发渲染
    if (sb.id !== this.sbId) {
      this.sbId = sb.id;
      this.done.clear();
    }
    if (sceneId.length > 0) {
      this.done.add(sceneId);
    }
    if (sb.scenes.length > 0 && this.done.size >= sb.scenes.length) {
      this.done.clear();
      const m = agentBus.createMessage('assembly', 'renderer', Topics.VIDEO_RENDER, {
        storyboardId: sb.id
      });
      agentBus.dispatch(m).catch((e: Object): void => {
        console.error(`[Assembly] render dispatch: ${JSON.stringify(e)}`);
      });
    }
  }
}
