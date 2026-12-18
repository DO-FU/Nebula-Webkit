#include "../media/NebulaVideo.h"
#include <cstdio>
using namespace winrt;
using namespace winrt::Windows::Media;
using namespace winrt::Windows::Media::Streaming::Adaptive;
int wmain(int argc, wchar_t** argv) {
 if (argc != 2) return 1;
 init_apartment();
 try {
   auto result=AdaptiveMediaSource::CreateFromUriAsync(winrt::Windows::Foundation::Uri(argv[1])).get();
   printf("adaptive source status %d\n", (int)result.Status());
   if (result.Status()!=AdaptiveMediaSourceCreationStatus::Success) return 2;
   auto source=result.MediaSource();
   auto frames = std::make_shared<std::atomic_uint>(0);
   auto errors = std::make_shared<std::atomic_uint>(0);
   Nebula::VideoPipeline output(
       [frames](auto const&, auto, auto) { ++*frames; },
       [errors](hresult) { ++*errors; });
   auto player = output.playback();
   player.IsMuted(true);
   output.open(source);
   player.Play();
   for (int i=0;i<60;i++) {
     Sleep(100);
     auto session=player.PlaybackSession();
     if (session.Position().count() > 10000000 && frames->load() >= 3) {
       auto initial = frames->load();
       Sleep(4000);
       auto delivered = frames->load() - initial;
       printf("HLS played %ux%u\n",session.NaturalVideoWidth(),session.NaturalVideoHeight());
       printf("D3D11 frames=%u errors=%u\n", delivered, errors->load());
       return session.NaturalVideoHeight() == 1080 && delivered >= 114 && !errors->load() ? 0 : 5;
     }
   }
   return 3;
 } catch(hresult_error const& ex){printf("HRESULT %08lx\n",(long)ex.code()); return 4;}
}
