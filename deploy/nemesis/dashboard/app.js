'use strict';
const $ = id => document.getElementById(id);
const shapes = {
  overview:'<rect x="3" y="3" width="7" height="7" rx="1"/><rect x="14" y="3" width="7" height="7" rx="1"/><rect x="3" y="14" width="7" height="7" rx="1"/><rect x="14" y="14" width="7" height="7" rx="1"/>',
  servers:'<rect x="3" y="3" width="18" height="7" rx="1.5"/><rect x="3" y="14" width="18" height="7" rx="1.5"/><path d="M6 6.5h1m-1 11h1m4-11h7m-7 11h7"/>',
  pulse:'<path d="M2 12h5l3-8 4 16 3-8h5"/>',
  sliders:'<path d="M3 6h8m5 0h5M3 17h3m5 0h10"/><circle cx="13.5" cy="6" r="2.5"/><circle cx="8.5" cy="17" r="2.5"/>',
  terminal:'<path d="m4 6 6 6-6 6m9 0h7"/>',
  layers:'<path d="m12 3 9 5-9 5-9-5 9-5Zm-9 9 9 5 9-5m-18 4 9 5 9-5"/>',
  database:'<ellipse cx="12" cy="5" rx="8" ry="3"/><path d="M4 5v13c0 4 16 4 16 0V5M4 12c0 4 16 4 16 0"/>',
  clock:'<circle cx="12" cy="12" r="9"/><path d="M12 6v6l4 2"/>',
  route:'<path d="M4 7h9m-4-4 4 4-4 4m11 6h-9m4-4-4 4 4 4"/>',
  shield:'<path d="m12 2 8 3v6c0 5-4 8-8 11-4-3-8-6-8-11V5l8-3Z"/><path d="m8 11 3 3 5-6"/>'
};
const icon = key => '<svg class="ico" viewBox="0 0 24 24" aria-hidden="true">'+shapes[key]+'</svg>';
document.querySelectorAll('[data-icon]').forEach(el => el.insertAdjacentHTML('afterbegin',icon(el.dataset.icon)));
const pages = {
  overview:['Gateway overview','Traffic, routing decisions and upstream health.','Overview'],
  backends:['Backend pool','Inspect eligibility, connection capacity and backend outcomes.','Backend pool'],
  activity:['Activity log','Eligibility changes observed between telemetry samples.','Activity log'],
  policy:['Routing policy','Adaptive Power of Two Choices configuration for this gateway.','Routing policy']
};
let samples = [], source = 'live', horizon = 60, generation = 0, query = '';
const fmt = new Intl.NumberFormat('en-US');
const date = new Intl.DateTimeFormat('en-GB',{month:'short',day:'2-digit',timeZone:'UTC'});
const time = value => new Date(value).toISOString().slice(11,19);
const esc = value => String(value).replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
const page = () => Object.hasOwn(pages,location.hash.slice(1)) ? location.hash.slice(1) : 'overview';
const nodeName = i => 'upstream-'+String(i+1).padStart(2,'0');
const percent = (n,d) => d ? (n*100/d).toFixed(1)+'%' : '—';
const stateClass = value => value === 'Eligible' ? '' : value === 'At capacity' ? 'warn' : 'bad';
function interval() {
  const last = samples.at(-1);
  const start = samples.findIndex(s => s.uptime >= last.uptime-horizon*1000);
  return samples.slice(Math.max(0,start-1));
}
function stat(name, value, unit, sub, symbol) {
  return '<div class="stat"><div class="statname">'+icon(symbol)+name+'</div><div class="statnum">'+value+' <span class="unit">'+unit+'</span></div><small>'+sub+'</small></div>';
}
let chartPoints = [], inspectedTime = null;
function graph(rows) {
  chartPoints = [];
  const points = rows.slice(1).map((s,i) => ({
    t:s.uptime, wall:s.time, rate:1000*(s.total-rows[i].total)/(s.uptime-rows[i].uptime)
  }));
  const head = '<div class="panel-head"><div><h2>Request throughput</h2><p>Completed upstream exchanges per second</p></div><select id="window" class="select" aria-label="Chart time window">'+[15,30,60].map(n => '<option value="'+n+'" '+(horizon===n?'selected':'')+'>Last '+n+' s</option>').join('')+'</select></div>';
  if (points.length < 2) return '<section class="panel">'+head+'<p class="empty">Collecting throughput samples…</p></section>';
  const peak = Math.max(...points.map(p=>p.rate));
  const scale = Math.max(4,Math.ceil(peak/4/10)*40);
  const first = points[0], last = points.at(-1);
  const coords = points.map(p=>[600*(p.t-first.t)/(last.t-first.t),150*(1-p.rate/scale)]);
  chartPoints = points.map((p,i)=>({...p, x:coords[i][0], y:coords[i][1]}));
  const line = coords.map(([x,y],i)=>(i?'L':'M')+x.toFixed(2)+' '+y.toFixed(2)).join(' ');
  const grid = [0,37.5,75,112.5,150].map(y=>'<path d="M0 '+y+'H600" stroke="#303845" stroke-dasharray="3 4" vector-effect="non-scaling-stroke"/>').join('');
  const labels = [1,.75,.5,.25,0].map(q=>'<span>'+Math.round(q*scale)+'</span>').join('');
  const ticks = [0,.25,.5,.75,1].map(q=>'<span>'+time(points[Math.round(q*(points.length-1))].wall)+'</span>').join('');
  const average = 1000*(rows.at(-1).total-rows[0].total)/(rows.at(-1).uptime-rows[0].uptime);
  return '<section class="panel">'+head+'<div class="chart"><div class="chartbody"><div class="axis">'+labels+'</div><div class="chartplot" id="throughput-inspector" tabindex="0" role="group" aria-label="Inspect throughput samples. Use left and right arrow keys." aria-describedby="chart-tip"><div id="chart-tip" class="chart-tip" role="status" hidden></div><svg viewBox="0 0 600 150" preserveAspectRatio="none" role="img" aria-label="Throughput, average '+average.toFixed(1)+' requests per second, peak '+peak.toFixed(1)+'">'+grid+'<path d="'+line+' L600 150 H0Z" fill="#dfbd7b" fill-opacity=".105"/><path d="'+line+'" fill="none" stroke="#dfbd7b" stroke-width="2" vector-effect="non-scaling-stroke" stroke-linejoin="round"/><g id="chart-marker" visibility="hidden"><path id="chart-guide" stroke="#9ca9b8" stroke-dasharray="3 3" vector-effect="non-scaling-stroke"/><circle id="chart-dot" r="3" fill="#dfbd7b" stroke="#0c1016" vector-effect="non-scaling-stroke"/></g></svg></div></div><div class="ticks">'+ticks+'</div></div><div class="plot-foot"><span class="legend">Throughput</span><span>Avg '+average.toFixed(1)+' &nbsp; Peak '+peak.toFixed(1)+'</span></div></section>';
}
function inspectPoint(index) {
  const point = chartPoints[index], plot = $('throughput-inspector');
  if (!point || !plot) return;
  inspectedTime = point.t;
  $('chart-guide').setAttribute('d', 'M'+point.x+' 0V150');
  $('chart-dot').setAttribute('cx', point.x);
  $('chart-dot').setAttribute('cy', point.y);
  $('chart-marker').setAttribute('visibility','visible');
  const tip = $('chart-tip');
  tip.hidden = false;
  tip.textContent = time(point.wall)+' UTC · '+point.rate.toFixed(1)+' req/s';
  tip.style.left = Math.max(0,Math.min(plot.clientWidth-tip.offsetWidth,point.x/600*plot.clientWidth-tip.offsetWidth/2))+'px';
}
function hideInspection() {
  inspectedTime = null;
  if ($('chart-tip')) $('chart-tip').hidden=true;
  if ($('chart-marker')) $('chart-marker').setAttribute('visibility','hidden');
}
function wireChart() {
  const plot = $('throughput-inspector');
  if (!plot) {inspectedTime=null;return;}
  const nearest = t => chartPoints.reduce((best,p,i)=>Math.abs(p.t-t)<Math.abs(chartPoints[best].t-t)?i:best,0);
  if (inspectedTime !== null) inspectPoint(nearest(inspectedTime));
  const pointAtPointer = e => {
    const rect=plot.getBoundingClientRect();
    const fraction=Math.max(0,Math.min(1,(e.clientX-rect.left)/rect.width));
    inspectPoint(nearest(chartPoints[0].t+fraction*(chartPoints.at(-1).t-chartPoints[0].t)));
  };
  plot.onpointermove=pointAtPointer;
  plot.onpointerdown=pointAtPointer;
  plot.onpointerleave=hideInspection;
  plot.onblur=hideInspection;
  plot.onfocus=()=>inspectPoint(inspectedTime===null?chartPoints.length-1:nearest(inspectedTime));
  plot.onkeydown=e=>{
    if(e.key==='Escape') {hideInspection();return;}
    if(!['ArrowLeft','ArrowRight','Home','End'].includes(e.key)) return;
    e.preventDefault();
    let index=inspectedTime===null?chartPoints.length-1:nearest(inspectedTime);
    if(e.key==='Home') index=0;
    else if(e.key==='End') index=chartPoints.length-1;
    else index+=e.key==='ArrowLeft'?-1:1;
    inspectPoint(Math.max(0,Math.min(chartPoints.length-1,index)));
  };
}
function distribution(rows) {
  const s = rows.at(-1), initial = rows[0];
  const total = s.total-initial.total;
  const values = s.nodes.map((n,i)=>({i,count:n.total-(initial.nodes[i]?.total ?? n.total)})).sort((a,b)=>b.count-a.count);
  return '<section class="panel share"><div class="panel-head"><div><h2>Traffic distribution</h2><p>Request share by backend · selected window</p></div></div><div class="distribution">'+values.slice(0,4).map(({i,count})=>'<div class="dist"><div class="dist-label"><span>'+nodeName(i)+'</span><span>'+percent(count,total)+'</span></div><div class="meter"><span style="width:'+(total?count*100/total:0)+'%"></span></div></div>').join('')+'</div>'+'<div class="plot-foot"><span>Window total</span><span>'+fmt.format(total)+' exchanges</span></div></section>';
}
function tableRows(s) {
  const rows = s.nodes.map((n,i)=>({n,i})).filter(({n,i})=>(nodeName(i)+' '+n.endpoint+' '+n.state).toLowerCase().includes(page()==='backends'?query.toLowerCase():''));
  return rows.map(({n,i})=>'<tr><td><button class="nodebutton" data-node="'+i+'">'+icon('servers')+nodeName(i)+'</button></td><td class="dim">'+esc(n.endpoint)+'</td><td><span class="state '+stateClass(n.state)+'">'+esc(n.state)+'</span></td><td>'+n.active+' / '+n.capacity+' <span class="loadbar"><i style="width:'+n.active*100/n.capacity+'%"></i></span></td><td>'+(n.latency==null?'—':n.latency.toFixed(2)+' ms')+'</td><td>'+percent(n.failed,n.total)+'</td><td>'+fmt.format(n.total)+'</td></tr>').join('') || '<tr><td colspan="7">No matching backends.</td></tr>';
}
function pool(s,full) {
  return '<section class="panel"><div class="panel-head"><div><h2>'+(full?'Configured backends':'Backend pool')+'</h2><p>Adaptive P2C · '+s.size+' configured</p></div>'+(full?'<input id="search" class="search" type="search" placeholder="Filter backends" aria-label="Filter backends" value="'+esc(query)+'">':'<a class="pool-link" href="#backends">Inspect pool</a>')+'</div><div class="tablewrap" tabindex="0" aria-label="Backend metrics"><table><thead><tr>'+['Backend','Endpoint','State','Connections','EWMA latency','Error rate','Completed'].map(t=>'<th scope="col">'+t+'</th>').join('')+'</tr></thead><tbody>'+tableRows(s)+'</tbody></table></div><div class="table-foot">'+s.eligible+' eligible / '+s.size+' configured'+(s.size>s.nodes.length?' · first 64 shown':'')+' · lifetime request counters</div></section>';
}
function rules(items) {
  return '<dl class="rules">'+items.map(([label,v])=>'<div><dt>'+label+'</dt><dd>'+v+'</dd></div>').join('')+'</dl>';
}
function policy(s) {
  return '<div class="policygrid"><section class="panel"><div class="panel-head"><div><h2>Selection weights</h2><p>Lower weighted score wins</p></div></div>'+rules(['Active connections','EWMA latency','Rolling errors','CPU telemetry'].map((n,i)=>[n,s.weights[i]]))+'<p class="sep">Missing CPU telemetry redistributes its weight.</p></section><section class="panel"><div class="panel-head"><h2>Timing and recovery</h2></div>'+rules([['EWMA alpha',s.alpha],['Reference latency',s.reference+' ms'],['Error window',s.window+' ms'],['Circuit cooldown',s.cooldown+' ms']])+'</section></div>';
}
function activity() {
  const events = [];
  samples.slice(1).forEach((s,index)=>s.nodes.forEach((n,i)=>{
    const prev = samples[index].nodes[i];
    if (prev && prev.state!==n.state) events.push('<div class="event"><time>'+time(s.time)+'</time><div><b>'+nodeName(i)+'</b> &nbsp;'+esc(prev.state)+' → '+esc(n.state)+'</div></div>');
  }));
  return '<section class="panel"><div class="panel-head"><div><h2>Eligibility transitions</h2><p>Newest first · sampled at one-second intervals</p></div></div>'+(events.length?events.reverse().join(''):'<p class="empty">No state changes in this session window.</p>')+'</section>';
}
function render() {
  const view = page(), [title,sub,crumb] = pages[view];
  $('title').textContent=title; $('subtitle').textContent=sub; $('crumb').textContent=crumb;
  document.title=title+' · Nemesis';
  document.querySelectorAll('nav a').forEach(a=>a.hash==='#'+view?a.setAttribute('aria-current','page'):a.removeAttribute('aria-current'));
  const s = samples.at(-1);
  if (!s) return;
  $('sample-time').textContent=date.format(s.time)+' · '+time(s.time)+' UTC';
  const rows=interval(), prev=samples.at(-2);
  const rate=prev?1000*(s.total-prev.total)/(s.uptime-prev.uptime):null;
  const stats='<section class="stats" aria-label="Gateway metrics">'+
    stat('Request rate',rate===null?'—':fmt.format(Math.round(rate)),'req/s','Latest sample interval','pulse')+
    stat('Active connections',s.active,'','Reserved upstream slots','route')+
    stat('Backend error rate',s.total?(100*s.failed/s.total).toFixed(2):'—','%',fmt.format(s.failed)+' failed exchanges','shield')+
    stat('Eligible backends',s.eligible,'/ '+s.size,'Available for routing','servers')+'</section>';
  const focused=document.activeElement?.id;
  const cursor=focused==='search'?$('search').selectionStart:null;
  $('content').innerHTML=view==='overview'?stats+'<div class="plot-row">'+graph(rows)+distribution(rows)+'</div>'+pool(s,false):
    view==='backends'?pool(s,true):view==='activity'?activity():policy(s);
  wireChart();
  if (focused && $(focused) && $('content').contains($(focused))) {
    $(focused).focus({preventScroll:true});
    if(cursor!==null) $(focused).setSelectionRange(cursor,cursor);
  }
}
function message(text) {
  $('notice').className=text?'note':'';
  $('notice').textContent=text;
}
// Validate the wire format before using numeric fields in charts or HTML.
function validSample(s) {
  const count = v => Number.isSafeInteger(v) && v >= 0;
  const finite = v => Number.isFinite(v) && v >= 0;
  return s && ['time','uptime','total','active','failed','eligible','size','denied'].every(k=>count(s[k])) &&
    s.time < 8.64e15 && ['alpha','reference','window','cooldown'].every(k=>finite(s[k])) &&
    Array.isArray(s.weights) && s.weights.length===4 && s.weights.every(finite) &&
    Array.isArray(s.nodes) && s.nodes.length<=64 && s.nodes.every(n=>n && typeof n.endpoint==='string' &&
      ['Eligible','Offline','Circuit open','At capacity'].includes(n.state) &&
      ['active','capacity','total','failed'].every(k=>count(n[k])) && n.capacity>0 &&
      (n.latency===null || finite(n.latency)));
}
let socket, reconnectTimer, staleTimer, retryDelay = 500;
function showSamples(data) {
  samples = data;
  $('content').setAttribute('aria-busy','false');
  if (!samples.length) {
    $('sample-time').textContent='Awaiting telemetry';
    $('content').innerHTML='<section class="panel empty"><h2>Waiting for the gateway</h2><p>Start Nemesis with the monitor socket printed by <code>make dashboard</code>, or select Recorded session to explore a previous run.</p></section>';
    if ($('detail').open) $('detail').close();
  }
  render();
  if ($('detail').open) {
    const index=Number($('detail').dataset.node);
    if (samples.at(-1)?.nodes[index]) renderDetail(index);
    else $('detail').close();
  }
}
function validHistory(data) {
  return Array.isArray(data) && data.length<=121 &&
    data.every((s,i)=>validSample(s) && (!i || s.uptime>data[i-1].uptime));
}
function connectLive(id) {
  const url=new URL('/ws', location.href);
  url.protocol=location.protocol==='https:'?'wss:':'ws:';
  socket=new WebSocket(url);
  socket.onmessage=e=>{
    if(id!==generation) return;
    try {
      const packet=JSON.parse(e.data);
      if(packet.type==='history' && validHistory(packet.samples)) showSamples(packet.samples);
      else if(packet.type==='sample' && validSample(packet.sample) &&
              (!samples.length || (packet.sample.instance===samples.at(-1).instance && packet.sample.uptime>samples.at(-1).uptime)))
        showSamples([...samples.slice(-120),packet.sample]);
      else throw Error('Invalid telemetry');
      retryDelay=500;message('');clearTimeout(staleTimer);
      if(samples.length) {
        const delay=Math.max(0,4500-(Date.now()-samples.at(-1).time));
        staleTimer=setTimeout(()=>message('Telemetry delayed. Showing the last received sample.'),delay);
      }
    } catch { socket.close(4000,'Invalid telemetry'); }
  };
  socket.onclose=()=>{
    if(id!==generation) return;
    clearTimeout(staleTimer);
    message('Live connection interrupted. Reconnecting…');
    reconnectTimer=setTimeout(()=>connectLive(id),retryDelay);
    retryDelay=Math.min(10000,retryDelay*2);
  };
}
async function load() {
  const id=++generation;
  clearTimeout(reconnectTimer);clearTimeout(staleTimer);
  if(socket) {socket.close();socket=null;}
  retryDelay=500;
  samples=[]; message('');
  $('sample-time').textContent='Loading session';
  $('content').setAttribute('aria-busy','true');$('content').textContent='Connecting…';
  if(source==='live') {connectLive(id);return;}
  try {
    const response=await fetch('recording.json');
    if(!response.ok) throw Error('unavailable');
    const data=await response.json();
    if(id!==generation) return;
    if(!validHistory(data)) throw Error('Invalid recording');
    showSamples(data);
  } catch {
    if(id!==generation) return;
    message('The recorded session could not be loaded.');
    $('content').setAttribute('aria-busy','false');
    $('content').innerHTML='<button class="btn" id="retry">Retry connection</button>';
  }
}
$('source').addEventListener('change',e=>{source=e.target.value;load();});
$('content').addEventListener('input',e=>{
  if(e.target.id==='search') {query=e.target.value;document.querySelector('tbody').innerHTML=tableRows(samples.at(-1));}
});
$('content').addEventListener('change',e=>{if(e.target.id==='window'){horizon=Number(e.target.value);render();}});
$('content').addEventListener('click',e=>{
  if(e.target.closest('#retry')) {load();return;}
  const button=e.target.closest('[data-node]');
  if(!button) return;
  const i=Number(button.dataset.node);
  $('detail').dataset.node=i;
  renderDetail(i);
  $('detail').setAttribute('aria-labelledby','detail-title');$('detail').showModal();
});
function renderDetail(i) {
  const s=samples.at(-1), n=s.nodes[i];
  $('detail-body').innerHTML='<h2 id="detail-title">'+nodeName(i)+'</h2><p class="dim">'+esc(n.endpoint)+'</p>'+rules([
    ['Sample time',time(s.time)+' UTC'],['Routing state',esc(n.state)],['Active / capacity',n.active+' / '+n.capacity],
    ['EWMA latency',n.latency==null?'Unavailable':n.latency.toFixed(2)+' ms'],['Completed',fmt.format(n.total)],['Backend failures',fmt.format(n.failed)]
  ]);
}
window.addEventListener('hashchange',()=>{render();$('main').focus({preventScroll:true});});
render();load();
